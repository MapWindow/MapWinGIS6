// SPDX-License-Identifier: MPL-2.0

/**
 * @file MapWinGISControl.cpp
 * @brief Implements vector loading, map navigation, ActiveX state reporting,
 * and host drawing.
 *
 * Redraws: every map or view change made through the control goes through
 * its MapView; the control calls FireViewChange when the MapView reports
 * that the frame changed. Loaded scenes queue background fill-mesh work and
 * publish completion through a message-only dispatch window. Publication and
 * OpenGL target warm-up wait until a pending layer change has been presented.
 * OnDraw composes
 * the MapView's render scene through its viewport into an offscreen frame
 * buffer and presents the finished
 * frame with a single blit, so every layer uses the same transformation and
 * the visible surface never shows a partially drawn frame.
 *
 * Pan caching: the last fully rendered layer frame is kept in a second
 * offscreen buffer. While the user drags the map (WM_LBUTTONDOWN through
 * WM_LBUTTONUP), OnDraw paints the background and blits the cached frame at
 * the accumulated pixel offset instead of re-rasterizing every layer on
 * each WM_MOUSEMOVE; the drag-end handler invalidates the cache so the new
 * view is rasterized once. The cache is invalidated on layer add/remove/
 * clear, zoom, resize, and backend-preference changes.
 */
#include "MapWinGISControl.h"

#include <atlconv.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <limits>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <wingdi.h>
#include <windowsx.h>
#include <shellapi.h>

#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "Oleacc.lib")

#include "ComConversion.h"
#include "InteractionCursors.h"
#include "PanBlit.h"
#include "mapwingis/core/Error.h"
#include "mapwingis/gdal/GdalEnvironment.h"
#include "mapwingis/projection/Projection.h"
#include "mapwingis/vector/VectorDataset.h"

OBJECT_ENTRY_AUTO(CLSID_MapWinGISControl, CMapWinGISControl)

namespace
{
    constexpr double kMouseWheelZoomFactor = 1.2;
    constexpr long kTileAttributionChild = 1;
    constexpr DISPID kLayerAddedDispId = 3;
    constexpr DISPID kLayerRemovedDispId = 4;
    constexpr DISPID kLayerMovedDispId = 5;
    constexpr DISPID kLayerVisibilityChangedDispId = 6;
    constexpr DISPID kLayerNameChangedDispId = 7;
    constexpr DISPID kLayersClearedDispId = 8;
    constexpr DISPID kLayerStyleChangedDispId = 9;

    [[nodiscard]] bool IsAccessibleSelf(const VARIANT& child) noexcept
    {
        return child.vt == VT_EMPTY ||
            (child.vt == VT_I4 && child.lVal == CHILDID_SELF);
    }

    [[nodiscard]] bool IsAccessibleTileAttribution(
        const VARIANT& child) noexcept
    {
        return child.vt == VT_I4 &&
            child.lVal == kTileAttributionChild;
    }

    [[nodiscard]] bool IsInternalTileAttributionTabTransition(
        const bool focused,
        const bool reverse,
        const bool reverseEntryPending) noexcept
    {
        return reverse ? focused || reverseEntryPending : !focused;
    }

    using VectorPreparationHook = void(*)(void*, bool) noexcept;
    std::atomic<VectorPreparationHook> g_vectorPreparationHook{nullptr};
    std::atomic<void*> g_vectorPreparationContext{nullptr};
#if defined(MWG_ACTIVEX_TEST_HOOKS)
    std::atomic<UINT> g_resultMarshallingFailureCall{0};
    std::atomic<HRESULT> g_resultMarshallingFailureCode{S_OK};
    std::atomic_bool g_tileAttributionOpenFailure{false};
#endif

    using mwg::activex::ComConversion::BstrToUtf8;
    using mwg::activex::ComConversion::CopyStringArray;
    using mwg::activex::ComConversion::CopyToBstr;
    using mwg::activex::ComConversion::CreateDiagnosticStringArray;
    using mwg::activex::ComConversion::DiagnosticToBstr;
    using mwg::activex::ComConversion::Utf8ToBstr;

    [[nodiscard]] std::filesystem::path DefaultTileDiskCachePath()
    {
        std::size_t length = 0;
        if (_wgetenv_s(&length, nullptr, 0, L"LOCALAPPDATA") != 0 ||
            length <= 1)
        {
            return {};
        }
        std::wstring localAppData(length, L'\0');
        if (_wgetenv_s(&length, localAppData.data(), localAppData.size(), L"LOCALAPPDATA") != 0)
        {
            return {};
        }
        localAppData.resize(length == 0 ? 0 : length - 1);
        if (localAppData.empty())
        {
            return {};
        }
        return std::filesystem::path(localAppData) /
            L"MapWinGIS6" / L"OpenStreetMapTiles.sqlite";
    }

    [[nodiscard]] HRESULT ResultMarshallingTestFailure(
        const UINT call) noexcept
    {
#if defined(MWG_ACTIVEX_TEST_HOOKS)
        if (g_resultMarshallingFailureCall.load(std::memory_order_acquire) == call)
        {
            return g_resultMarshallingFailureCode.load(std::memory_order_relaxed);
        }
#else
        static_cast<void>(call);
#endif
        return S_OK;
    }

    [[nodiscard]] HRESULT SetControlComErrorInfo(
        const char* message,
        REFIID sourceIid,
        const HRESULT errorCode) noexcept
    {
        try
        {
            const CA2W wideMessage(message, CP_UTF8);
            return AtlReportError(CLSID_MapWinGISControl, wideMessage, sourceIid, errorCode);
        }
        catch (...)
        {
            return errorCode;
        }
    }

    [[nodiscard]] HRESULT SetComErrorInfo(
        const char* message,
        const HRESULT errorCode) noexcept
    {
        return SetControlComErrorInfo(message, IID_IMapWinGISControlGdal, errorCode);
    }

    [[nodiscard]] HRESULT CopyLayerId(const mwg::LayerId id, LONGLONG* destination) noexcept
    {
        if (id.value > static_cast<std::uint64_t>(std::numeric_limits<LONGLONG>::max()))
        {
            return E_UNEXPECTED;
        }
        *destination = static_cast<LONGLONG>(id.value);
        return S_OK;
    }

    [[nodiscard]] HRESULT ToLayerId(
        const LONGLONG value,
        mwg::LayerId& id) noexcept
    {
        if (value <= 0)
        {
            return E_INVALIDARG;
        }
        id = mwg::LayerId{static_cast<std::uint64_t>(value)};
        return S_OK;
    }

    [[nodiscard]] HRESULT BstrToPath(
        const BSTR value,
        std::filesystem::path& path) noexcept
    {
        if (value == nullptr)
        {
            return E_INVALIDARG;
        }
        const UINT length = ::SysStringLen(value);
        if (length == 0 ||
            std::wstring_view(value, length).find(L'\0') != std::wstring_view::npos)
        {
            return E_INVALIDARG;
        }
        try
        {
            path = std::filesystem::path(
                std::wstring(value, static_cast<std::size_t>(length)));
            return S_OK;
        }
        catch (const std::bad_alloc&)
        {
            return E_OUTOFMEMORY;
        }
        catch (...)
        {
            return E_INVALIDARG;
        }
    }

    struct PreparedVectorDataset final
    {
        std::shared_ptr<mwg::VectorDataset> dataset;
        std::shared_ptr<const mwg::rendering::VectorRenderScene> scene;
        LONGLONG featureCount = 0;
    };

    [[nodiscard]] PreparedVectorDataset PrepareVectorDataset(
        const std::filesystem::path& datasetPath)
    {
        std::shared_ptr<mwg::VectorDataset> dataset =
            mwg::VectorDataset::Open(datasetPath);
        if (dataset->LayerCount() == 0)
        {
            throw mwg::CoreError("Vector dataset contains no layers");
        }
        const mwg::ShapeType shapeType =
            mwg::BaseShapeType(dataset->Layer(0).Type());
        if (shapeType != mwg::ShapeType::Point &&
            shapeType != mwg::ShapeType::MultiPoint &&
            shapeType != mwg::ShapeType::Polygon &&
            shapeType != mwg::ShapeType::PolyLine)
        {
            throw mwg::CoreError(
                "Vector rendering supports point, polygon, and polyline layers");
        }

        mwg::Map candidate;
        candidate.AddLayer(dataset);
        mwg::rendering::MapRenderScene scene =
            mwg::rendering::CreateMapRenderScene(candidate);
        for (const mwg::rendering::SkippedLayer& skipped : scene.skippedLayers)
        {
            if (skipped.reason == mwg::rendering::LayerSkipReason::Failed)
            {
                throw mwg::CoreError(skipped.message);
            }
        }

        std::shared_ptr<const mwg::rendering::VectorRenderScene> preparedScene;
        if (scene.layers.empty())
        {
            auto emptyScene = std::make_shared<mwg::rendering::VectorRenderScene>();
            emptyScene->sourceFeatureCount = dataset->Layer(0).FeatureCount();
            preparedScene = std::move(emptyScene);
        }
        else
        {
            // The candidate map is discarded, so this is the only owner of the
            // geometry; MapView stores the same snapshot without copying it.
            preparedScene = std::move(scene.layers.front().scene);
        }

        if (preparedScene == nullptr)
        {
            throw mwg::CoreError("Layer render scene is missing");
        }
        if (std::cmp_greater(
                preparedScene->sourceFeatureCount,
                std::numeric_limits<LONGLONG>::max()))
        {
            throw mwg::CoreError("Map feature count is out of range");
        }
        const LONGLONG count =
            static_cast<LONGLONG>(preparedScene->sourceFeatureCount);
        return {std::move(dataset), std::move(preparedScene), count};
    }

    template <typename Operation>
    [[nodiscard]] HRESULT RunViewOperation(
        Operation&& operation,
        bool& changed)
    {
        try
        {
            changed = std::forward<Operation>(operation)();
            return S_OK;
        }
        catch (const std::bad_alloc&)
        {
            return SetControlComErrorInfo("Out of memory while updating the map view.", IID_IMapWinGISControl4, E_OUTOFMEMORY);
        }
        catch (const mwg::InvalidArgument& exception)
        {
            return SetControlComErrorInfo(
                exception.what(),
                IID_IMapWinGISControl4,
                E_INVALIDARG);
        }
        catch (const std::exception& exception)
        {
            return SetControlComErrorInfo(
                exception.what(),
                IID_IMapWinGISControl4,
                E_FAIL);
        }
        catch (...)
        {
            return SetControlComErrorInfo("An unexpected error occurred while updating the map view.", IID_IMapWinGISControl4, E_UNEXPECTED);
        }
    }

    [[nodiscard]] bool ZoomAtAndCenter(
        mwg::MapView& view,
        const mwg::ScreenPoint& anchor,
        const double factor,
        const std::optional<mwg::MapPoint>& targetCenter)
    {
        if (!view.ZoomAt(anchor, factor))
        {
            return false;
        }

        if (targetCenter.has_value())
        {
            const std::optional<mwg::MapPoint> zoomedCenter =
                view.GetViewport().Center();
            if (zoomedCenter.has_value())
            {
                static_cast<void>(view.Pan(
                    targetCenter->x - zoomedCenter->x,
                    targetCenter->y - zoomedCenter->y));
            }
        }
        return true;
    }

    /// Explains why a scene without drawable layers drew nothing: the map
    /// has no layers, a layer could not be rendered, or every layer is
    /// hidden or has nothing to draw.
    [[nodiscard]] std::wstring_view EmptySceneDiagnostic(
        const mwg::rendering::MapRenderScene& scene) noexcept
    {
        if (scene.skippedLayers.empty())
        {
            return L"There are no layers to render.";
        }
        for (const mwg::rendering::SkippedLayer& skipped : scene.skippedLayers)
        {
            if (skipped.reason == mwg::rendering::LayerSkipReason::Failed)
            {
                return L"No layer was rendered; one or more layers could not be prepared for rendering.";
            }
        }
        return L"No layer was rendered; every layer is hidden or has no geometry to draw.";
    }

    [[nodiscard]] const wchar_t* BackendName(
        const std::optional<mwg::activex::VectorRenderBackendKind> backend) noexcept
    {
        if (!backend.has_value())
        {
            return L"Not rendered";
        }

        return *backend == mwg::activex::VectorRenderBackendKind::OpenGL
            ? L"OpenGL"
            : L"GDI";
    }

    [[nodiscard]] const wchar_t* PreferenceName(
        const mwg::activex::VectorRenderBackendPreference preference) noexcept
    {
        switch (preference)
        {
        case mwg::activex::VectorRenderBackendPreference::Automatic:
            return L"Automatic";
        case mwg::activex::VectorRenderBackendPreference::OpenGL:
            return L"OpenGL";
        case mwg::activex::VectorRenderBackendPreference::Gdi:
            return L"GDI";
        default:
            return L"Automatic";
        }
    }
}

#if defined(MWG_ACTIVEX_TEST_HOOKS)
// Test-only export (MWG_ENABLE_ACTIVEX_TEST_HOOKS / MwgEnableActiveXTestHooks).
// Distributed binaries are built without it, so the hook stays null there.
extern "C" __declspec(dllexport) void __cdecl
MapWinGISControlSetVectorPreparationHookForTesting(
    void(*const hook)(void*, bool) noexcept,
    void* const context) noexcept
{
    g_vectorPreparationContext.store(context, std::memory_order_relaxed);
    g_vectorPreparationHook.store(hook, std::memory_order_release);
}

extern "C" __declspec(dllexport) void __cdecl
MapWinGISControlSetResultMarshallingFailureForTesting(
    const UINT call,
    const HRESULT failure) noexcept
{
    g_resultMarshallingFailureCode.store(failure, std::memory_order_relaxed);
    g_resultMarshallingFailureCall.store(call, std::memory_order_release);
}

extern "C" __declspec(dllexport) void __cdecl
MapWinGISControlSetTileAttributionOpenFailureForTesting(
    const bool fail) noexcept
{
    g_tileAttributionOpenFailure.store(fail, std::memory_order_release);
}
#endif

struct CMapWinGISControl::VectorLoadState final
{
    std::shared_ptr<mwg::VectorDataset> dataset;
    std::shared_ptr<const mwg::rendering::VectorRenderScene> scene;
    LONGLONG featureCount = 0;
    LONGLONG layerId = 0;
    bool cancelRequestedOnOwner = false;
    bool committed = false;
    bool ownerFinalized = false;
};

CMapWinGISControl::CMapWinGISControl()
    : _gdalEvents(
          m_vec,
          &CMapWinGISControl::DispatchGdalNotifications,
          this)
{
    try
    {
        const mwg::TileManagerOptions& options = _view.GetTileCacheOptions();
        (void)_view.SetTileCacheConfiguration(
            options.memoryCacheBytes,
            options.diskCacheBytes,
            DefaultTileDiskCachePath());
    }
    catch (const std::exception& exception)
    {
        ::OutputDebugStringA(exception.what());
    }
    catch (...)
    {
        ::OutputDebugStringW(
            L"MapWinGIS: unable to configure the background tile cache.\n");
    }
    _interaction.SetDragThreshold(
        ::GetSystemMetrics(SM_CXDRAG), ::GetSystemMetrics(SM_CYDRAG));
    _gdalEvents.SetCompletionCallback(
        &CMapWinGISControl::CompleteVectorLoad,
        this);
    _layerChangeObserverId = _view.AddLayerChangeObserver(
        [this](const mwg::MapLayerChange& change) noexcept
        {
            QueueLayerChange(change);
        });
}

void CMapWinGISControl::DispatchLayerChange(
    const mwg::MapLayerChange& change) noexcept
{
    DISPID eventId = DISPID_UNKNOWN;
    VARIANTARG arguments[3]{};
    UINT argumentCount = 0;
    const auto layerId =
        static_cast<LONGLONG>(change.layerId.value);

    switch (change.type)
    {
    case mwg::MapLayerChangeType::Added:
        eventId = kLayerAddedDispId;
        argumentCount = 2;
        arguments[0].vt = VT_I4;
        arguments[0].lVal = static_cast<LONG>(change.newPosition);
        arguments[1].vt = VT_I8;
        arguments[1].llVal = layerId;
        break;
    case mwg::MapLayerChangeType::Removed:
        eventId = kLayerRemovedDispId;
        argumentCount = 2;
        arguments[0].vt = VT_I4;
        arguments[0].lVal = static_cast<LONG>(change.oldPosition);
        arguments[1].vt = VT_I8;
        arguments[1].llVal = layerId;
        break;
    case mwg::MapLayerChangeType::Moved:
        eventId = kLayerMovedDispId;
        argumentCount = 3;
        arguments[0].vt = VT_I4;
        arguments[0].lVal = static_cast<LONG>(change.newPosition);
        arguments[1].vt = VT_I4;
        arguments[1].lVal = static_cast<LONG>(change.oldPosition);
        arguments[2].vt = VT_I8;
        arguments[2].llVal = layerId;
        break;
    case mwg::MapLayerChangeType::VisibilityChanged:
        eventId = kLayerVisibilityChangedDispId;
        argumentCount = 2;
        arguments[0].vt = VT_BOOL;
        arguments[0].boolVal = change.visible ? VARIANT_TRUE : VARIANT_FALSE;
        arguments[1].vt = VT_I8;
        arguments[1].llVal = layerId;
        break;
    case mwg::MapLayerChangeType::NameChanged:
        eventId = kLayerNameChangedDispId;
        argumentCount = 1;
        arguments[0].vt = VT_I8;
        arguments[0].llVal = layerId;
        break;
    case mwg::MapLayerChangeType::Cleared:
        eventId = kLayersClearedDispId;
        break;
    case mwg::MapLayerChangeType::DrawingOptionsChanged:
        eventId = kLayerStyleChangedDispId;
        argumentCount = 1;
        arguments[0].vt = VT_I8;
        arguments[0].llVal = layerId;
        break;
    }
    if (eventId == DISPID_UNKNOWN)
    {
        return;
    }

    try
    {
        std::vector<ATL::CComPtr<IUnknown>> sinks;
        sinks.reserve(static_cast<std::size_t>(m_vec.GetSize()));
        for (int index = 0; index < m_vec.GetSize(); ++index)
        {
            if (IUnknown* sink = m_vec.GetAt(index); sink != nullptr)
            {
                sinks.emplace_back(sink);
            }
        }
        for (const ATL::CComPtr<IUnknown>& sink : sinks)
        {
            ATL::CComQIPtr<IDispatch> dispatch(sink);
            if (dispatch == nullptr)
            {
                continue;
            }
            DISPPARAMS parameters{
                argumentCount == 0 ? nullptr : arguments,
                nullptr,
                argumentCount,
                0};
            if (FAILED(dispatch->Invoke(
                    eventId,
                    IID_NULL,
                    LOCALE_USER_DEFAULT,
                    DISPATCH_METHOD,
                    &parameters,
                    nullptr,
                    nullptr,
                    nullptr)))
            {
                _view.LogDiagnostic(
                    "A layer change COM event sink returned an error.");
            }
        }
    }
    catch (...)
    {
        ::OutputDebugStringW(
            L"MapWinGIS: failed to deliver a layer change COM event.\n");
    }
}

void CMapWinGISControl::QueueLayerChange(
    const mwg::MapLayerChange& change) noexcept
{
    try
    {
        _pendingLayerChanges.push_back(change);
    }
    catch (...)
    {
        _view.LogDiagnostic(
            "A map layer change event could not be queued for COM delivery.");
    }
}

void CMapWinGISControl::FlushLayerChanges() noexcept
{
    // Host callbacks can release the final reference. This method must be the
    // last control operation at each call site before returning.
    if (_flushingLayerChanges)
    {
        return;
    }

    ATL::CComPtr<CMapWinGISControl> lifetime(this);
    _flushingLayerChanges = true;
    struct FlushGuard final
    {
        bool& flushing;

        ~FlushGuard()
        {
            flushing = false;
        }
    } flushGuard{_flushingLayerChanges};

    while (!_pendingLayerChanges.empty())
    {
        std::vector<mwg::MapLayerChange> changes;
        changes.swap(_pendingLayerChanges);
        for (const mwg::MapLayerChange& change : changes)
        {
            DispatchLayerChange(change);
        }
    }
}

void CMapWinGISControl::DiscardLayerChanges(
    const std::size_t firstChange) noexcept
{
    if (firstChange < _pendingLayerChanges.size())
    {
        _pendingLayerChanges.resize(firstChange);
    }
}

STDMETHODIMP CMapWinGISControl::Load(IStream* stream)
{
    if (stream != nullptr)
    {
        LARGE_INTEGER offset{};
        ULARGE_INTEGER position{};
        STATSTG stat{};
        if (SUCCEEDED(stream->Seek(offset, STREAM_SEEK_CUR, &position)) &&
            SUCCEEDED(stream->Stat(&stat, STATFLAG_NONAME)) &&
            stat.cbSize.QuadPart >= position.QuadPart &&
            stat.cbSize.QuadPart - position.QuadPart == sizeof(DWORD))
        {
            // Before the property map had entries, ATL saved only its version.
            static const ATL::ATL_PROPMAP_ENTRY emptyMap[] = {{}};
            return IPersistStreamInit_Load(stream, emptyMap);
        }
    }

    return ATL::IPersistStreamInitImpl<CMapWinGISControl>::Load(stream);
}

STDMETHODIMP CMapWinGISControl::InterfaceSupportsErrorInfo(REFIID interfaceId)
{
    return IsEqualIID(interfaceId, IID_IMapWinGISControl) ||
        IsEqualIID(interfaceId, IID_IMapWinGISControl2) ||
        IsEqualIID(interfaceId, IID_IMapWinGISControl3) ||
        IsEqualIID(interfaceId, IID_IMapWinGISControl4) ||
        IsEqualIID(interfaceId, IID_IMapWinGISControl5) ||
        IsEqualIID(interfaceId, IID_IMapWinGISControl6) ||
        IsEqualIID(interfaceId, IID_IMapWinGISControl7) ||
        IsEqualIID(interfaceId, IID_IMapWinGISControlGdal) ||
        IsEqualIID(interfaceId, IID_IMapWinGISControlProjection) ||
        IsEqualIID(interfaceId, IID_IMapWinGISControlLayerStyle) ||
        IsEqualIID(interfaceId, IID_IMapWinGISControlLayerStyle2) ||
        IsEqualIID(interfaceId, IID_IMapWinGISControlTiles) ||
        IsEqualIID(interfaceId, IID_IMapWinGISControlTiles2) ||
        IsEqualIID(interfaceId, IID_IMapWinGISControlDiagnostics) ? S_OK : S_FALSE;
}

STDMETHODIMP CMapWinGISControl::get_MouseMode(LONG* const mode)
{
    if (mode == nullptr)
    {
        return SetControlComErrorInfo("The mouse mode output pointer is null.", IID_IMapWinGISControl6, E_POINTER);
    }
    *mode = static_cast<LONG>(_interaction.ActiveMode());
    return S_OK;
}

STDMETHODIMP CMapWinGISControl::put_MouseMode(const LONG mode)
{
    if (mode < 0 || mode > 2)
    {
        return SetControlComErrorInfo("The mouse mode is not supported.", IID_IMapWinGISControl6, E_INVALIDARG);
    }
    const auto selected = static_cast<mwg::activex::MouseMode>(mode);
    if (selected != _interaction.ActiveMode())
    {
        CancelInteraction();
        (void)_interaction.SetActiveMode(selected);
        UpdateInteractionCursor();
    }
    return S_OK;
}

STDMETHODIMP CMapWinGISControl::TranslateAccelerator(LPMSG message)
{
    if (message == nullptr)
    {
        return E_POINTER;
    }
    const bool reverse =
        (::GetKeyState(VK_SHIFT) & 0x8000) != 0;
    const bool handlesTab =
        message->wParam == VK_TAB &&
        IsInternalTileAttributionTabTransition(
            _tileAttributionFocused,
            reverse,
            _tileAttributionReverseEntryPending);
    if (_tileAttributionBoundsValid &&
        (message->wParam == VK_RETURN ||
         (message->wParam == VK_SPACE && _tileAttributionFocused) ||
         handlesTab))
    {
        BOOL handled = FALSE;
        if (message->message == WM_KEYDOWN)
        {
            (void)OnKeyDown(
                message->message,
                message->wParam,
                message->lParam,
                handled);
        }
        else if (message->message == WM_KEYUP)
        {
            (void)OnKeyUp(
                message->message,
                message->wParam,
                message->lParam,
                handled);
        }
        if (handled)
        {
            return S_OK;
        }
    }
    if (message->wParam == VK_SPACE &&
        (message->message == WM_KEYDOWN || message->message == WM_KEYUP))
    {
        SetSpaceOverride(message->message == WM_KEYDOWN);
        return S_OK;
    }
    return ATL::IOleInPlaceActiveObjectImpl<CMapWinGISControl>::TranslateAccelerator(message);
}

STDMETHODIMP CMapWinGISControl::get_accParent(IDispatch** const parent)
{
    if (parent == nullptr)
    {
        return E_POINTER;
    }
    *parent = nullptr;
    return E_NOTIMPL;
}

STDMETHODIMP CMapWinGISControl::get_accChildCount(long* const count)
{
    if (count == nullptr)
    {
        return E_POINTER;
    }
    *count = _tileAttributionBoundsValid ? 1 : 0;
    return S_OK;
}

STDMETHODIMP CMapWinGISControl::get_accChild(
    const VARIANT,
    IDispatch** const dispatch)
{
    if (dispatch == nullptr)
    {
        return E_POINTER;
    }
    *dispatch = nullptr;
    return S_FALSE;
}

STDMETHODIMP CMapWinGISControl::get_accName(
    const VARIANT child,
    BSTR* const name)
{
    if (name == nullptr)
    {
        return E_POINTER;
    }
    *name = nullptr;
    if (IsAccessibleSelf(child))
    {
        *name = ::SysAllocString(L"MapWinGIS map");
        return *name != nullptr ? S_OK : E_OUTOFMEMORY;
    }
    if (!IsAccessibleTileAttribution(child) ||
        !_tileAttributionBoundsValid)
    {
        return E_INVALIDARG;
    }
    return Utf8ToBstr(_view.GetTileProvider().Attribution(), name);
}

STDMETHODIMP CMapWinGISControl::get_accValue(
    const VARIANT,
    BSTR* const value)
{
    if (value == nullptr)
    {
        return E_POINTER;
    }
    *value = nullptr;
    return S_FALSE;
}

STDMETHODIMP CMapWinGISControl::get_accDescription(
    const VARIANT,
    BSTR* const description)
{
    if (description == nullptr)
    {
        return E_POINTER;
    }
    *description = nullptr;
    return S_FALSE;
}

STDMETHODIMP CMapWinGISControl::get_accRole(
    const VARIANT child,
    VARIANT* const role)
{
    if (role == nullptr)
    {
        return E_POINTER;
    }
    ::VariantInit(role);
    role->vt = VT_I4;
    role->lVal = IsAccessibleSelf(child)
        ? ROLE_SYSTEM_CLIENT
        : IsAccessibleTileAttribution(child) ? ROLE_SYSTEM_LINK : 0;
    return role->lVal != 0 ? S_OK : E_INVALIDARG;
}

STDMETHODIMP CMapWinGISControl::get_accState(
    const VARIANT child,
    VARIANT* const state)
{
    if (state == nullptr)
    {
        return E_POINTER;
    }
    ::VariantInit(state);
    state->vt = VT_I4;
    if (IsAccessibleSelf(child))
    {
        state->lVal = STATE_SYSTEM_FOCUSABLE;
        return S_OK;
    }
    if (!IsAccessibleTileAttribution(child))
    {
        return E_INVALIDARG;
    }
    state->lVal = STATE_SYSTEM_FOCUSABLE | STATE_SYSTEM_LINKED;
    if (_tileAttributionBoundsValid)
    {
        if (_tileAttributionFocused)
        {
            state->lVal |= STATE_SYSTEM_FOCUSED;
        }
    }
    else
    {
        state->lVal |= STATE_SYSTEM_UNAVAILABLE | STATE_SYSTEM_INVISIBLE;
    }
    return S_OK;
}

STDMETHODIMP CMapWinGISControl::get_accHelp(
    const VARIANT,
    BSTR* const help)
{
    if (help == nullptr)
    {
        return E_POINTER;
    }
    *help = nullptr;
    return S_FALSE;
}

STDMETHODIMP CMapWinGISControl::get_accHelpTopic(
    BSTR* const topic,
    const VARIANT,
    long* const context)
{
    if (topic == nullptr || context == nullptr)
    {
        return E_POINTER;
    }
    *topic = nullptr;
    *context = 0;
    return S_FALSE;
}

STDMETHODIMP CMapWinGISControl::get_accKeyboardShortcut(
    const VARIANT child,
    BSTR* const shortcut)
{
    if (shortcut == nullptr)
    {
        return E_POINTER;
    }
    if (!IsAccessibleTileAttribution(child) ||
        !_tileAttributionBoundsValid)
    {
        *shortcut = nullptr;
        return S_FALSE;
    }
    *shortcut = ::SysAllocString(L"Enter");
    return *shortcut != nullptr ? S_OK : E_OUTOFMEMORY;
}

STDMETHODIMP CMapWinGISControl::get_accFocus(VARIANT* const child)
{
    if (child == nullptr)
    {
        return E_POINTER;
    }
    ::VariantInit(child);
    child->vt = VT_I4;
    child->lVal = _tileAttributionFocused &&
            _tileAttributionBoundsValid
        ? kTileAttributionChild
        : CHILDID_SELF;
    return S_OK;
}

STDMETHODIMP CMapWinGISControl::get_accSelection(VARIANT* const child)
{
    if (child == nullptr)
    {
        return E_POINTER;
    }
    ::VariantInit(child);
    child->vt = VT_EMPTY;
    return S_FALSE;
}

STDMETHODIMP CMapWinGISControl::get_accDefaultAction(
    const VARIANT child,
    BSTR* const action)
{
    if (action == nullptr)
    {
        return E_POINTER;
    }
    if (!IsAccessibleTileAttribution(child) ||
        !_tileAttributionBoundsValid)
    {
        *action = nullptr;
        return S_FALSE;
    }
    *action = ::SysAllocString(L"Open");
    return *action != nullptr ? S_OK : E_OUTOFMEMORY;
}

STDMETHODIMP CMapWinGISControl::accSelect(
    const long flags,
    const VARIANT child)
{
    if (!IsAccessibleTileAttribution(child) ||
        !_tileAttributionBoundsValid ||
        (flags & SELFLAG_TAKEFOCUS) == 0)
    {
        return E_INVALIDARG;
    }
    if (m_bWndLess && m_spInPlaceSite != nullptr)
    {
        const HRESULT result = m_spInPlaceSite->SetFocus(TRUE);
        if (FAILED(result))
        {
            return result;
        }
    }
    else if (m_hWnd != nullptr)
    {
        (void)::SetFocus(m_hWnd);
        if (::GetFocus() != m_hWnd)
        {
            return E_FAIL;
        }
    }
    _tileAttributionFocused = true;
    _tileAttributionReverseEntryPending = false;
    FireViewChange();
    return S_OK;
}

STDMETHODIMP CMapWinGISControl::accLocation(
    long* const left,
    long* const top,
    long* const width,
    long* const height,
    const VARIANT child)
{
    if (left == nullptr || top == nullptr ||
        width == nullptr || height == nullptr)
    {
        return E_POINTER;
    }
    if (!IsAccessibleTileAttribution(child) ||
        !_tileAttributionBoundsValid)
    {
        return E_INVALIDARG;
    }
    RECT screenBounds = _tileAttributionBounds;
    HWND coordinateWindow = m_hWnd;
    if (m_bWndLess && m_spInPlaceSite != nullptr)
    {
        if (FAILED(m_spInPlaceSite->GetWindow(&coordinateWindow)))
        {
            return E_FAIL;
        }
        ::OffsetRect(&screenBounds, m_rcPos.left, m_rcPos.top);
    }
    if (coordinateWindow == nullptr)
    {
        return S_FALSE;
    }
    (void)::MapWindowPoints(
        coordinateWindow,
        HWND_DESKTOP,
        reinterpret_cast<POINT*>(&screenBounds),
        2);
    *left = screenBounds.left;
    *top = screenBounds.top;
    *width = screenBounds.right - screenBounds.left;
    *height = screenBounds.bottom - screenBounds.top;
    return S_OK;
}

STDMETHODIMP CMapWinGISControl::accNavigate(
    const long direction,
    const VARIANT start,
    VARIANT* const end)
{
    if (end == nullptr)
    {
        return E_POINTER;
    }
    ::VariantInit(end);
    end->vt = VT_I4;
    end->lVal = CHILDID_SELF;
    if (!_tileAttributionBoundsValid)
    {
        return S_FALSE;
    }
    if (IsAccessibleSelf(start) &&
        (direction == NAVDIR_FIRSTCHILD ||
         direction == NAVDIR_DOWN ||
         direction == NAVDIR_NEXT))
    {
        end->lVal = kTileAttributionChild;
        return S_OK;
    }
    if (IsAccessibleTileAttribution(start) &&
        (direction == NAVDIR_UP ||
         direction == NAVDIR_PREVIOUS))
    {
        return S_OK;
    }
    return S_FALSE;
}

STDMETHODIMP CMapWinGISControl::accHitTest(
    const long left,
    const long top,
    VARIANT* const child)
{
    if (child == nullptr)
    {
        return E_POINTER;
    }
    ::VariantInit(child);
    child->vt = VT_I4;
    child->lVal = CHILDID_SELF;
    if (!_tileAttributionBoundsValid)
    {
        return S_OK;
    }
    long boundsLeft = 0;
    long boundsTop = 0;
    long boundsWidth = 0;
    long boundsHeight = 0;
    VARIANT attribution;
    ::VariantInit(&attribution);
    attribution.vt = VT_I4;
    attribution.lVal = kTileAttributionChild;
    if (SUCCEEDED(accLocation(
            &boundsLeft,
            &boundsTop,
            &boundsWidth,
            &boundsHeight,
            attribution)) &&
        left >= boundsLeft &&
        top >= boundsTop &&
        left < boundsLeft + boundsWidth &&
        top < boundsTop + boundsHeight)
    {
        child->lVal = kTileAttributionChild;
    }
    return S_OK;
}

STDMETHODIMP CMapWinGISControl::accDoDefaultAction(const VARIANT child)
{
    if (!IsAccessibleTileAttribution(child) ||
        !_tileAttributionBoundsValid)
    {
        return DISP_E_MEMBERNOTFOUND;
    }
    return OpenTileAttribution() ? S_OK : E_FAIL;
}

STDMETHODIMP CMapWinGISControl::put_accName(const VARIANT, const BSTR)
{
    return DISP_E_MEMBERNOTFOUND;
}

STDMETHODIMP CMapWinGISControl::put_accValue(const VARIANT, const BSTR)
{
    return DISP_E_MEMBERNOTFOUND;
}

STDMETHODIMP CMapWinGISControl::BeginGdalOperation(
    BSTR algorithmPath,
    SAFEARRAY* arguments,
    LONGLONG* operationId)
{
    if (operationId == nullptr)
    {
        return SetComErrorInfo("The operation ID output pointer is null.", E_POINTER);
    }
    *operationId = 0;
    const HRESULT dispatchWindowResult = _gdalEvents.EnsureDispatchWindow();
    if (FAILED(dispatchWindowResult))
    {
        return SetComErrorInfo("The GDAL notification window could not be created.", dispatchWindowResult);
    }

    std::string algorithm;
    std::vector<std::string> commandLineArguments;
    HRESULT result = S_OK;
    try
    {
        result = BstrToUtf8(algorithmPath, algorithm);
        if (FAILED(result) || algorithm.empty())
        {
            return SetComErrorInfo("The GDAL algorithm path is null or empty.", E_INVALIDARG);
        }

        result = CopyStringArray(arguments, commandLineArguments);
        if (FAILED(result))
        {
            return SetComErrorInfo("The GDAL argument array is invalid.", result);
        }
    }
    catch (const std::bad_alloc&)
    {
        return SetComErrorInfo("Out of memory while preparing the GDAL operation.", E_OUTOFMEMORY);
    }
    catch (const std::exception& exception)
    {
        return SetComErrorInfo(exception.what(), E_INVALIDARG);
    }
    catch (...)
    {
        return SetComErrorInfo("An unexpected error occurred while preparing the GDAL operation.", E_UNEXPECTED);
    }

    try
    {
        *operationId = static_cast<LONGLONG>(
            _gdalEvents.Begin(
                std::move(algorithm),
                std::move(commandLineArguments)));
        return S_OK;
    }
    catch (const std::bad_alloc&)
    {
        return SetComErrorInfo("Out of memory while starting the GDAL operation.", E_OUTOFMEMORY);
    }
    catch (const std::exception& exception)
    {
        return SetComErrorInfo(exception.what(), E_FAIL);
    }
    catch (...)
    {
        return SetComErrorInfo("An unexpected error occurred while starting the GDAL operation.", E_UNEXPECTED);
    }
}

STDMETHODIMP CMapWinGISControl::CancelGdalOperation(const LONGLONG operationId)
{
    if (operationId <= 0)
    {
        return SetComErrorInfo("The GDAL operation ID must be positive.", E_INVALIDARG);
    }
    if (_vectorLoadOperations.contains(
            static_cast<std::uint64_t>(operationId)))
    {
        return SetComErrorInfo(
            "The operation ID belongs to an asynchronous vector load.",
            E_INVALIDARG);
    }

    switch (_gdalEvents.Cancel(static_cast<std::uint64_t>(operationId)))
    {
    case mwg::activex::GdalCancelResult::Requested:
        return S_OK;
    case mwg::activex::GdalCancelResult::AlreadyRequested:
    case mwg::activex::GdalCancelResult::Completed:
        return S_FALSE;
    case mwg::activex::GdalCancelResult::NotFound:
    default:
        return SetComErrorInfo("The GDAL operation ID was not found.", E_INVALIDARG);
    }
}

STDMETHODIMP CMapWinGISControl::EndGdalOperation(
    const LONGLONG operationId, VARIANT_BOOL* succeeded, VARIANT_BOOL* cancelled,
    LONG* errorCode, LONG* callbackErrorCode, BSTR* callbackError,
    BSTR* summary, BSTR* diagnostics, SAFEARRAY** warnings)
{
    if (succeeded == nullptr || cancelled == nullptr || errorCode == nullptr ||
        callbackErrorCode == nullptr || callbackError == nullptr ||
        summary == nullptr || diagnostics == nullptr || warnings == nullptr)
        return SetComErrorInfo("One or more GDAL result output pointers are null.", E_POINTER);
    *succeeded = VARIANT_FALSE;
    *cancelled = VARIANT_FALSE;
    *errorCode = 0;
    *callbackErrorCode = 0;
    *callbackError = nullptr;
    *summary = nullptr;
    *diagnostics = nullptr;
    *warnings = nullptr;
    if (operationId <= 0)
        return SetComErrorInfo("The GDAL operation ID must be positive.", E_INVALIDARG);
    if (_vectorLoadOperations.contains(
            static_cast<std::uint64_t>(operationId)))
    {
        return SetComErrorInfo(
            "The operation ID belongs to an asynchronous vector load.",
            E_INVALIDARG);
    }

    DispatchGdalNotifications(this);
    if (_vectorLoadOperations.contains(
            static_cast<std::uint64_t>(operationId)))
    {
        return SetComErrorInfo(
            "The operation ID belongs to an asynchronous vector load.",
            E_INVALIDARG);
    }

    mwg::activex::GdalOperationLookup lookup;
    try
    {
        lookup = _gdalEvents.GetResult(static_cast<std::uint64_t>(operationId));
    }
    catch (const std::bad_alloc&)
    {
        return SetComErrorInfo("Out of memory while retrieving the GDAL operation result.", E_OUTOFMEMORY);
    }
    catch (const std::exception& exception)
    {
        return SetComErrorInfo(exception.what(), E_FAIL);
    }
    catch (...)
    {
        return SetComErrorInfo("An unexpected error occurred while retrieving the GDAL operation result.", E_UNEXPECTED);
    }

    if (lookup.status == mwg::activex::GdalEndResult::Pending)
        return SetComErrorInfo("The GDAL operation has not finished or is still delivering events.", E_PENDING);
    if (lookup.status != mwg::activex::GdalEndResult::Ended || !lookup.result.has_value())
        return SetComErrorInfo("The GDAL operation ID was not found.", E_INVALIDARG);

    const auto& value = *lookup.result;
    BSTR callbackText = nullptr;
    BSTR summaryText = nullptr;
    BSTR diagnosticText = nullptr;
    SAFEARRAY* warningArray = nullptr;
    const auto releaseMarshalledOutputs = [&]() noexcept
    {
        ::SysFreeString(callbackText);
        ::SysFreeString(summaryText);
        ::SysFreeString(diagnosticText);
        if (warningArray != nullptr)
        {
            ::SafeArrayDestroy(warningArray);
        }
    };
    HRESULT result = ResultMarshallingTestFailure(1);
    if (SUCCEEDED(result)) result = DiagnosticToBstr(value.callbackError, &callbackText);
    if (SUCCEEDED(result)) result = ResultMarshallingTestFailure(2);
    if (SUCCEEDED(result)) result = DiagnosticToBstr(value.summary, &summaryText);
    if (SUCCEEDED(result)) result = ResultMarshallingTestFailure(3);
    if (SUCCEEDED(result)) result = DiagnosticToBstr(value.diagnostics, &diagnosticText);
    if (SUCCEEDED(result)) result = ResultMarshallingTestFailure(4);
    if (SUCCEEDED(result)) result = CreateDiagnosticStringArray(value.warnings, &warningArray);
    if (FAILED(result))
    {
        releaseMarshalledOutputs();
        return SetComErrorInfo("The completed GDAL result could not be marshalled to COM.", result);
    }

    mwg::activex::GdalOperationLookup consumed;
    try
    {
        consumed = _gdalEvents.End(static_cast<std::uint64_t>(operationId));
    }
    catch (const std::bad_alloc&)
    {
        releaseMarshalledOutputs();
        return SetComErrorInfo("Out of memory while retrieving the GDAL operation result.", E_OUTOFMEMORY);
    }
    catch (const std::exception& exception)
    {
        releaseMarshalledOutputs();
        return SetComErrorInfo(exception.what(), E_FAIL);
    }
    catch (...)
    {
        releaseMarshalledOutputs();
        return SetComErrorInfo("An unexpected error occurred while retrieving the GDAL operation result.", E_UNEXPECTED);
    }
    if (consumed.status == mwg::activex::GdalEndResult::Pending)
    {
        releaseMarshalledOutputs();
        return SetComErrorInfo("The GDAL operation has not finished or is still delivering events.", E_PENDING);
    }
    if (consumed.status != mwg::activex::GdalEndResult::Ended ||
        !consumed.result.has_value())
    {
        releaseMarshalledOutputs();
        return SetComErrorInfo("The GDAL operation ID was not found.", E_INVALIDARG);
    }

    *succeeded = value.succeeded ? VARIANT_TRUE : VARIANT_FALSE;
    *cancelled = value.cancelled ? VARIANT_TRUE : VARIANT_FALSE;
    *errorCode = value.errorCode;
    *callbackErrorCode = value.callbackErrorCode;
    *callbackError = callbackText;
    *summary = summaryText;
    *diagnostics = diagnosticText;
    *warnings = warningArray;
    return S_OK;
}

STDMETHODIMP CMapWinGISControl::get_CoreInitialized(VARIANT_BOOL* initialized)
{
    if (initialized == nullptr)
    {
        return SetControlComErrorInfo("The initialized output pointer is null.", IID_IMapWinGISControl, E_POINTER);
    }

    *initialized = mwg::GdalEnvironment::IsInitialized() ? VARIANT_TRUE : VARIANT_FALSE;
    return S_OK;
}

STDMETHODIMP CMapWinGISControl::LoadVectorDataset(BSTR path)
{
    ATL::CComPtr<CMapWinGISControl> lifetime(this);
    return LoadVectorDatasetImpl(path, nullptr, IID_IMapWinGISControl);
}

STDMETHODIMP CMapWinGISControl::LoadVectorDatasetEx(
    BSTR path,
    LONGLONG* layerId)
{
    ATL::CComPtr<CMapWinGISControl> lifetime(this);
    if (layerId == nullptr)
    {
        return SetControlComErrorInfo("The layer ID output pointer is null.", IID_IMapWinGISControl4, E_POINTER);
    }
    *layerId = 0;
    return LoadVectorDatasetImpl(path, layerId, IID_IMapWinGISControl4);
}

STDMETHODIMP CMapWinGISControl::get_MapProjection(BSTR* wkt)
{
    if (wkt == nullptr)
    {
        return SetControlComErrorInfo(
            "The map projection output pointer is null.",
            IID_IMapWinGISControlProjection,
            E_POINTER);
    }
    *wkt = nullptr;
    try
    {
        const std::optional<mwg::Projection>& projection =
            _view.GetMap().Projection();
        return Utf8ToBstr(
            projection.has_value() ? projection->ExportToWkt() : std::string{},
            wkt);
    }
    catch (const std::bad_alloc&)
    {
        return SetControlComErrorInfo(
            "Out of memory while reading the map projection.",
            IID_IMapWinGISControlProjection,
            E_OUTOFMEMORY);
    }
    catch (const std::exception& exception)
    {
        return SetControlComErrorInfo(
            exception.what(),
            IID_IMapWinGISControlProjection,
            E_FAIL);
    }
    catch (...)
    {
        return SetControlComErrorInfo(
            "An unexpected error occurred while reading the map projection.",
            IID_IMapWinGISControlProjection,
            E_UNEXPECTED);
    }
}

STDMETHODIMP CMapWinGISControl::put_MapProjection(BSTR wkt)
{
    if (wkt == nullptr)
    {
        return SetControlComErrorInfo(
            "The map projection is null.",
            IID_IMapWinGISControlProjection,
            E_INVALIDARG);
    }
    try
    {
        std::string wktText;
        const HRESULT conversion = BstrToUtf8(wkt, wktText);
        if (FAILED(conversion))
        {
            return SetControlComErrorInfo(
                "The map projection WKT is invalid.",
                IID_IMapWinGISControlProjection,
                conversion);
        }
        if (wktText.empty())
        {
            _view.ClearProjection();
        }
        else
        {
            _view.SetProjection(mwg::Projection::FromWkt(wktText));
        }
        InvalidateLayerCache();
        FireViewChange();
        return S_OK;
    }
    catch (const std::bad_alloc&)
    {
        return SetControlComErrorInfo(
            "Out of memory while setting the map projection.",
            IID_IMapWinGISControlProjection,
            E_OUTOFMEMORY);
    }
    catch (const mwg::InvalidArgument& exception)
    {
        return SetControlComErrorInfo(
            exception.what(),
            IID_IMapWinGISControlProjection,
            E_INVALIDARG);
    }
    catch (const std::exception& exception)
    {
        return SetControlComErrorInfo(
            exception.what(),
            IID_IMapWinGISControlProjection,
            E_FAIL);
    }
    catch (...)
    {
        return SetControlComErrorInfo(
            "An unexpected error occurred while setting the map projection.",
            IID_IMapWinGISControlProjection,
            E_UNEXPECTED);
    }
}

STDMETHODIMP CMapWinGISControl::get_MapEpsg(LONG* epsg)
{
    if (epsg == nullptr)
    {
        return SetControlComErrorInfo(
            "The EPSG output pointer is null.",
            IID_IMapWinGISControlProjection,
            E_POINTER);
    }
    *epsg = -1;
    try
    {
        const std::optional<mwg::Projection>& projection =
            _view.GetMap().Projection();
        if (projection.has_value() && projection->Epsg().has_value())
        {
            *epsg = static_cast<LONG>(*projection->Epsg());
        }
        return S_OK;
    }
    catch (const std::exception& exception)
    {
        return SetControlComErrorInfo(
            exception.what(),
            IID_IMapWinGISControlProjection,
            E_FAIL);
    }
    catch (...)
    {
        return SetControlComErrorInfo(
            "An unexpected error occurred while reading the map EPSG code.",
            IID_IMapWinGISControlProjection,
            E_UNEXPECTED);
    }
}

STDMETHODIMP CMapWinGISControl::LayerProjection(
    const LONGLONG layerId,
    BSTR* wkt)
{
    if (wkt == nullptr)
    {
        return SetControlComErrorInfo(
            "The layer projection output pointer is null.",
            IID_IMapWinGISControlProjection,
            E_POINTER);
    }
    *wkt = nullptr;
    mwg::LayerId id{};
    if (FAILED(ToLayerId(layerId, id)))
    {
        return SetControlComErrorInfo(
            "Layer ID must be positive.",
            IID_IMapWinGISControlProjection,
            E_INVALIDARG);
    }
    const mwg::MapLayer* const layer = _view.GetMap().FindLayer(id);
    if (layer == nullptr)
    {
        return SetControlComErrorInfo(
            "Layer ID was not found.",
            IID_IMapWinGISControlProjection,
            E_INVALIDARG);
    }
    try
    {
        const mwg::Projection projection = layer->Source().Projection();
        return Utf8ToBstr(
            projection.IsEmpty() ? std::string{} : projection.ExportToWkt(),
            wkt);
    }
    catch (const std::bad_alloc&)
    {
        return SetControlComErrorInfo(
            "Out of memory while reading the layer projection.",
            IID_IMapWinGISControlProjection,
            E_OUTOFMEMORY);
    }
    catch (const std::exception& exception)
    {
        return SetControlComErrorInfo(
            exception.what(),
            IID_IMapWinGISControlProjection,
            E_FAIL);
    }
    catch (...)
    {
        return SetControlComErrorInfo(
            "An unexpected error occurred while reading the layer projection.",
            IID_IMapWinGISControlProjection,
            E_UNEXPECTED);
    }
}

STDMETHODIMP CMapWinGISControl::LayerEpsg(
    const LONGLONG layerId,
    LONG* epsg)
{
    if (epsg == nullptr)
    {
        return SetControlComErrorInfo(
            "The EPSG output pointer is null.",
            IID_IMapWinGISControlProjection,
            E_POINTER);
    }
    *epsg = -1;
    mwg::LayerId id{};
    if (FAILED(ToLayerId(layerId, id)))
    {
        return SetControlComErrorInfo(
            "Layer ID must be positive.",
            IID_IMapWinGISControlProjection,
            E_INVALIDARG);
    }
    const mwg::MapLayer* const layer = _view.GetMap().FindLayer(id);
    if (layer == nullptr)
    {
        return SetControlComErrorInfo(
            "Layer ID was not found.",
            IID_IMapWinGISControlProjection,
            E_INVALIDARG);
    }
    try
    {
        const std::optional<int> value = layer->Source().Projection().Epsg();
        if (value.has_value())
        {
            *epsg = static_cast<LONG>(*value);
        }
        return S_OK;
    }
    catch (const std::exception& exception)
    {
        return SetControlComErrorInfo(
            exception.what(),
            IID_IMapWinGISControlProjection,
            E_FAIL);
    }
    catch (...)
    {
        return SetControlComErrorInfo(
            "An unexpected error occurred while reading the layer EPSG code.",
            IID_IMapWinGISControlProjection,
            E_UNEXPECTED);
    }
}

STDMETHODIMP CMapWinGISControl::ProbeVectorProjection(
    BSTR path,
    LONG* epsg,
    BSTR* wkt,
    VARIANT_BOOL* matchesMapProjection)
{
    if (epsg == nullptr || wkt == nullptr || matchesMapProjection == nullptr)
    {
        return SetControlComErrorInfo(
            "A projection probe output pointer is null.",
            IID_IMapWinGISControlProjection,
            E_POINTER);
    }
    *epsg = -1;
    *wkt = nullptr;
    *matchesMapProjection = VARIANT_FALSE;
    std::filesystem::path datasetPath;
    const HRESULT pathResult = BstrToPath(path, datasetPath);
    if (FAILED(pathResult))
    {
        return SetControlComErrorInfo(
            "The dataset path is null or empty.",
            IID_IMapWinGISControlProjection,
            pathResult);
    }
    try
    {
        const std::shared_ptr<mwg::VectorDataset> dataset =
            mwg::VectorDataset::Open(datasetPath);
        if (dataset->LayerCount() == 0)
        {
            return SetControlComErrorInfo(
                "Vector dataset contains no layers.",
                IID_IMapWinGISControlProjection,
                E_FAIL);
        }
        const mwg::Projection projection = dataset->Layer(0).Projection();
        const std::optional<int> code = projection.Epsg();
        std::string wktText = projection.IsEmpty()
            ? std::string{}
            : projection.ExportToWkt();
        BSTR wktResult = nullptr;
        const HRESULT conversion = Utf8ToBstr(wktText, &wktResult);
        if (FAILED(conversion))
        {
            return SetControlComErrorInfo(
                "The probed projection could not be marshalled to COM.",
                IID_IMapWinGISControlProjection,
                conversion);
        }
        *wkt = wktResult;
        if (code.has_value())
        {
            *epsg = static_cast<LONG>(*code);
        }
        const std::optional<mwg::Projection>& mapProjection =
            _view.GetMap().Projection();
        if (mapProjection.has_value() && projection.IsSame(*mapProjection))
        {
            *matchesMapProjection = VARIANT_TRUE;
        }
        return S_OK;
    }
    catch (const std::bad_alloc&)
    {
        return SetControlComErrorInfo(
            "Out of memory while probing the vector projection.",
            IID_IMapWinGISControlProjection,
            E_OUTOFMEMORY);
    }
    catch (const std::exception& exception)
    {
        return SetControlComErrorInfo(
            exception.what(),
            IID_IMapWinGISControlProjection,
            E_FAIL);
    }
    catch (...)
    {
        return SetControlComErrorInfo(
            "An unexpected error occurred while probing the vector projection.",
            IID_IMapWinGISControlProjection,
            E_UNEXPECTED);
    }
}

STDMETHODIMP CMapWinGISControl::LayerDisplayProjection(
    const LONGLONG layerId,
    BSTR* wkt)
{
    if (wkt == nullptr)
    {
        return SetControlComErrorInfo(
            "The layer display projection output pointer is null.",
            IID_IMapWinGISControlProjection,
            E_POINTER);
    }
    *wkt = nullptr;
    mwg::LayerId id{};
    if (FAILED(ToLayerId(layerId, id)))
    {
        return SetControlComErrorInfo(
            "Layer ID must be positive.",
            IID_IMapWinGISControlProjection,
            E_INVALIDARG);
    }
    const mwg::MapLayer* const layer = _view.GetMap().FindLayer(id);
    if (layer == nullptr)
    {
        return SetControlComErrorInfo(
            "Layer ID was not found.",
            IID_IMapWinGISControlProjection,
            E_INVALIDARG);
    }
    try
    {
        const std::optional<mwg::Projection>& projection =
            layer->DisplayProjection();
        return Utf8ToBstr(
            projection.has_value() ? projection->ExportToWkt() : std::string{},
            wkt);
    }
    catch (const std::bad_alloc&)
    {
        return SetControlComErrorInfo(
            "Out of memory while reading the layer display projection.",
            IID_IMapWinGISControlProjection,
            E_OUTOFMEMORY);
    }
    catch (const std::exception& exception)
    {
        return SetControlComErrorInfo(
            exception.what(),
            IID_IMapWinGISControlProjection,
            E_FAIL);
    }
    catch (...)
    {
        return SetControlComErrorInfo(
            "An unexpected error occurred while reading the layer display projection.",
            IID_IMapWinGISControlProjection,
            E_UNEXPECTED);
    }
}

STDMETHODIMP CMapWinGISControl::LayerDisplayEpsg(
    const LONGLONG layerId,
    LONG* epsg)
{
    if (epsg == nullptr)
    {
        return SetControlComErrorInfo(
            "The EPSG output pointer is null.",
            IID_IMapWinGISControlProjection,
            E_POINTER);
    }
    *epsg = -1;
    mwg::LayerId id{};
    if (FAILED(ToLayerId(layerId, id)))
    {
        return SetControlComErrorInfo(
            "Layer ID must be positive.",
            IID_IMapWinGISControlProjection,
            E_INVALIDARG);
    }
    const mwg::MapLayer* const layer = _view.GetMap().FindLayer(id);
    if (layer == nullptr)
    {
        return SetControlComErrorInfo(
            "Layer ID was not found.",
            IID_IMapWinGISControlProjection,
            E_INVALIDARG);
    }
    try
    {
        const std::optional<mwg::Projection>& projection =
            layer->DisplayProjection();
        if (projection.has_value())
        {
            const std::optional<int> value = projection->Epsg();
            if (value.has_value())
            {
                *epsg = static_cast<LONG>(*value);
            }
        }
        return S_OK;
    }
    catch (const std::exception& exception)
    {
        return SetControlComErrorInfo(
            exception.what(),
            IID_IMapWinGISControlProjection,
            E_FAIL);
    }
    catch (...)
    {
        return SetControlComErrorInfo(
            "An unexpected error occurred while reading the layer display EPSG code.",
            IID_IMapWinGISControlProjection,
            E_UNEXPECTED);
    }
}

STDMETHODIMP CMapWinGISControl::get_TileLayerVisible(
    VARIANT_BOOL* const visible)
{
    if (visible == nullptr)
    {
        return SetControlComErrorInfo(
            "The tile visibility output pointer is null.",
            IID_IMapWinGISControlTiles,
            E_POINTER);
    }
    *visible = _view.IsTileLayerVisible() ? VARIANT_TRUE : VARIANT_FALSE;
    return S_OK;
}

STDMETHODIMP CMapWinGISControl::put_TileLayerVisible(
    const VARIANT_BOOL visible)
{
    if (_view.SetTileLayerVisible(visible != VARIANT_FALSE))
    {
        InvalidateLayerCache();
        FireViewChange();
    }
    return S_OK;
}

STDMETHODIMP CMapWinGISControl::get_TileProviderId(BSTR* const providerId)
{
    if (providerId == nullptr)
    {
        return SetControlComErrorInfo(
            "The tile provider ID output pointer is null.",
            IID_IMapWinGISControlTiles,
            E_POINTER);
    }
    *providerId = nullptr;
    return Utf8ToBstr(_view.GetTileProvider().Id(), providerId);
}

STDMETHODIMP CMapWinGISControl::get_TileProviderName(BSTR* const providerName)
{
    if (providerName == nullptr)
    {
        return SetControlComErrorInfo(
            "The tile provider name output pointer is null.",
            IID_IMapWinGISControlTiles,
            E_POINTER);
    }
    *providerName = nullptr;
    return Utf8ToBstr(_view.GetTileProvider().Name(), providerName);
}

STDMETHODIMP CMapWinGISControl::get_TileZoom(LONG* const zoom)
{
    if (zoom == nullptr)
    {
        return SetControlComErrorInfo(
            "The tile zoom output pointer is null.",
            IID_IMapWinGISControlTiles,
            E_POINTER);
    }
    const std::optional<int> level = _view.GetSelectedTileMatrixLevel();
    *zoom = level.has_value() ? static_cast<LONG>(*level) : -1;
    return S_OK;
}

STDMETHODIMP CMapWinGISControl::get_TileMemoryCacheBytes(
    LONGLONG* const bytes)
{
    if (bytes == nullptr)
    {
        return SetControlComErrorInfo(
            "The tile memory cache size output pointer is null.",
            IID_IMapWinGISControlTiles,
            E_POINTER);
    }
    const std::size_t value =
        _view.GetTileCacheOptions().memoryCacheBytes;
    *bytes = static_cast<LONGLONG>(
        std::min<std::size_t>(
            value,
            static_cast<std::size_t>(
                std::numeric_limits<LONGLONG>::max())));
    return S_OK;
}

STDMETHODIMP CMapWinGISControl::put_TileMemoryCacheBytes(
    const LONGLONG bytes)
{
    if (bytes < 0 ||
        static_cast<unsigned long long>(bytes) >
            static_cast<unsigned long long>(
                std::numeric_limits<std::size_t>::max()))
    {
        return SetControlComErrorInfo(
            "The tile memory cache size is outside the supported range.",
            IID_IMapWinGISControlTiles,
            E_INVALIDARG);
    }
    try
    {
        const mwg::TileManagerOptions& options =
            _view.GetTileCacheOptions();
        if (_view.SetTileCacheConfiguration(
                static_cast<std::size_t>(bytes),
                options.diskCacheBytes,
                options.diskCachePath))
        {
            InvalidateLayerCache();
            FireViewChange();
        }
        return S_OK;
    }
    catch (const std::bad_alloc&)
    {
        return SetControlComErrorInfo(
            "Out of memory while setting the tile cache configuration.",
            IID_IMapWinGISControlTiles,
            E_OUTOFMEMORY);
    }
    catch (const std::exception& exception)
    {
        return SetControlComErrorInfo(
            exception.what(),
            IID_IMapWinGISControlTiles,
            E_FAIL);
    }
    catch (...)
    {
        return SetControlComErrorInfo(
            "An unexpected error occurred while setting the tile cache configuration.",
            IID_IMapWinGISControlTiles,
            E_UNEXPECTED);
    }
}

STDMETHODIMP CMapWinGISControl::get_TileDiskCacheBytes(
    LONGLONG* const bytes)
{
    if (bytes == nullptr)
    {
        return SetControlComErrorInfo(
            "The tile disk cache size output pointer is null.",
            IID_IMapWinGISControlTiles,
            E_POINTER);
    }
    const std::size_t value = _view.GetTileCacheOptions().diskCacheBytes;
    *bytes = static_cast<LONGLONG>(
        std::min<std::size_t>(
            value,
            static_cast<std::size_t>(
                std::numeric_limits<LONGLONG>::max())));
    return S_OK;
}

STDMETHODIMP CMapWinGISControl::put_TileDiskCacheBytes(
    const LONGLONG bytes)
{
    if (bytes < 0 ||
        static_cast<unsigned long long>(bytes) >
            static_cast<unsigned long long>(
                std::numeric_limits<std::size_t>::max()))
    {
        return SetControlComErrorInfo(
            "The tile disk cache size is outside the supported range.",
            IID_IMapWinGISControlTiles,
            E_INVALIDARG);
    }
    try
    {
        const mwg::TileManagerOptions& options =
            _view.GetTileCacheOptions();
        if (_view.SetTileCacheConfiguration(
                options.memoryCacheBytes,
                static_cast<std::size_t>(bytes),
                options.diskCachePath))
        {
            InvalidateLayerCache();
            FireViewChange();
        }
        return S_OK;
    }
    catch (const std::bad_alloc&)
    {
        return SetControlComErrorInfo(
            "Out of memory while setting the tile cache configuration.",
            IID_IMapWinGISControlTiles,
            E_OUTOFMEMORY);
    }
    catch (const std::exception& exception)
    {
        return SetControlComErrorInfo(
            exception.what(),
            IID_IMapWinGISControlTiles,
            E_FAIL);
    }
    catch (...)
    {
        return SetControlComErrorInfo(
            "An unexpected error occurred while setting the tile cache configuration.",
            IID_IMapWinGISControlTiles,
            E_UNEXPECTED);
    }
}

STDMETHODIMP CMapWinGISControl::get_TileDiskCachePath(BSTR* const path)
{
    if (path == nullptr)
    {
        return SetControlComErrorInfo(
            "The tile disk cache path output pointer is null.",
            IID_IMapWinGISControlTiles,
            E_POINTER);
    }
    *path = nullptr;
    return CopyToBstr(
        _view.GetTileCacheOptions().diskCachePath.native(),
        path);
}

STDMETHODIMP CMapWinGISControl::put_TileDiskCachePath(BSTR path)
{
    if (path == nullptr)
    {
        return SetControlComErrorInfo(
            "The tile disk cache path is null.",
            IID_IMapWinGISControlTiles,
            E_INVALIDARG);
    }
    try
    {
        std::wstring value(path, static_cast<std::size_t>(::SysStringLen(path)));
        if (value.find(L'\0') != std::wstring::npos)
        {
            return SetControlComErrorInfo(
                "The tile disk cache path contains an embedded NUL character.",
                IID_IMapWinGISControlTiles,
                E_INVALIDARG);
        }
        const mwg::TileManagerOptions& options =
            _view.GetTileCacheOptions();
        if (_view.SetTileCacheConfiguration(
                options.memoryCacheBytes,
                options.diskCacheBytes,
                std::filesystem::path(std::move(value))))
        {
            InvalidateLayerCache();
            FireViewChange();
        }
        return S_OK;
    }
    catch (const std::bad_alloc&)
    {
        return SetControlComErrorInfo(
            "Out of memory while setting the tile cache path.",
            IID_IMapWinGISControlTiles,
            E_OUTOFMEMORY);
    }
    catch (const std::exception& exception)
    {
        return SetControlComErrorInfo(
            exception.what(),
            IID_IMapWinGISControlTiles,
            E_FAIL);
    }
    catch (...)
    {
        return SetControlComErrorInfo(
            "An unexpected error occurred while setting the tile cache path.",
            IID_IMapWinGISControlTiles,
            E_UNEXPECTED);
    }
}

STDMETHODIMP CMapWinGISControl::ClearTileCache()
{
    try
    {
        _view.ClearTileCache();
        InvalidateLayerCache();
        FireViewChange();
        return S_OK;
    }
    catch (const std::bad_alloc&)
    {
        return SetControlComErrorInfo(
            "Out of memory while clearing the tile cache.",
            IID_IMapWinGISControlTiles,
            E_OUTOFMEMORY);
    }
    catch (const std::exception& exception)
    {
        return SetControlComErrorInfo(
            exception.what(),
            IID_IMapWinGISControlTiles,
            E_FAIL);
    }
    catch (...)
    {
        return SetControlComErrorInfo(
            "An unexpected error occurred while clearing the tile cache.",
            IID_IMapWinGISControlTiles,
            E_UNEXPECTED);
    }
}

STDMETHODIMP CMapWinGISControl::get_TileAttribution(BSTR* const attribution)
{
    if (attribution == nullptr)
    {
        return SetControlComErrorInfo(
            "The tile attribution output pointer is null.",
            IID_IMapWinGISControlTiles,
            E_POINTER);
    }
    *attribution = nullptr;
    return Utf8ToBstr(_view.GetTileProvider().Attribution(), attribution);
}

STDMETHODIMP CMapWinGISControl::get_TileAttributionUrl(BSTR* const url)
{
    if (url == nullptr)
    {
        return SetControlComErrorInfo(
            "The tile attribution URL output pointer is null.",
            IID_IMapWinGISControlTiles,
            E_POINTER);
    }
    *url = nullptr;
    return Utf8ToBstr(_view.GetTileProvider().AttributionUrl(), url);
}

STDMETHODIMP CMapWinGISControl::get_TileProviderCount(LONG* const count)
{
    if (count == nullptr)
    {
        return SetControlComErrorInfo(
            "The tile provider count output pointer is null.",
            IID_IMapWinGISControlTiles2,
            E_POINTER);
    }
    *count = static_cast<LONG>(
        std::min<std::size_t>(
            _view.TileProviderCount(),
            static_cast<std::size_t>(std::numeric_limits<LONG>::max())));
    return S_OK;
}

STDMETHODIMP CMapWinGISControl::GetTileProviderId(
    const LONG index,
    BSTR* const providerId)
{
    if (providerId == nullptr)
    {
        return SetControlComErrorInfo(
            "The tile provider id output pointer is null.",
            IID_IMapWinGISControlTiles2,
            E_POINTER);
    }
    *providerId = nullptr;
    if (index < 0)
    {
        return SetControlComErrorInfo(
            "The tile provider index is negative.",
            IID_IMapWinGISControlTiles2,
            E_INVALIDARG);
    }
    try
    {
        const auto id = _view.TileProviderId(static_cast<std::size_t>(index));
        if (!id.has_value())
        {
            return SetControlComErrorInfo(
                "The tile provider index is out of range.",
                IID_IMapWinGISControlTiles2,
                E_INVALIDARG);
        }
        return Utf8ToBstr(*id, providerId);
    }
    catch (const std::bad_alloc&)
    {
        return SetControlComErrorInfo(
            "Out of memory while reading the tile provider id.",
            IID_IMapWinGISControlTiles2,
            E_OUTOFMEMORY);
    }
    catch (...)
    {
        return SetControlComErrorInfo(
            "An unexpected error occurred while reading the tile provider id.",
            IID_IMapWinGISControlTiles2,
            E_UNEXPECTED);
    }
}

STDMETHODIMP CMapWinGISControl::SelectTileProvider(BSTR providerId)
{
    if (providerId == nullptr)
    {
        return SetControlComErrorInfo(
            "The tile provider id is null.",
            IID_IMapWinGISControlTiles2,
            E_INVALIDARG);
    }
    try
    {
        std::string id;
        const HRESULT conversion = BstrToUtf8(providerId, id);
        if (FAILED(conversion))
        {
            return SetControlComErrorInfo(
                "The tile provider id is not valid UTF-8.",
                IID_IMapWinGISControlTiles2,
                conversion);
        }
        const bool alreadyActive = id == _view.GetTileProvider().Id();
        if (!_view.SetTileProvider(id))
        {
            return SetControlComErrorInfo(
                "The tile provider is not registered.",
                IID_IMapWinGISControlTiles2,
                E_INVALIDARG);
        }
        if (!alreadyActive)
        {
            InvalidateLayerCache();
            FireViewChange();
        }
        return S_OK;
    }
    catch (const std::bad_alloc&)
    {
        return SetControlComErrorInfo(
            "Out of memory while selecting the tile provider.",
            IID_IMapWinGISControlTiles2,
            E_OUTOFMEMORY);
    }
    catch (...)
    {
        return SetControlComErrorInfo(
            "An unexpected error occurred while selecting the tile provider.",
            IID_IMapWinGISControlTiles2,
            E_UNEXPECTED);
    }
}

STDMETHODIMP CMapWinGISControl::RegisterTileProvider(
    BSTR id,
    BSTR name,
    BSTR urlTemplate,
    const LONG epsg,
    const TileAddressingScheme addressingScheme,
    const LONG minZoom,
    const LONG maxZoom,
    BSTR attribution,
    BSTR attributionUrl)
{
    try
    {
        std::string providerId;
        std::string providerName;
        std::string templateText;
        std::string attributionText;
        std::string attributionLink;
        for (const auto& entry : {
                 std::pair{id, &providerId},
                 std::pair{name, &providerName},
                 std::pair{urlTemplate, &templateText}})
        {
            if (entry.first == nullptr)
            {
                return SetControlComErrorInfo(
                    "A required tile provider string argument is null.",
                    IID_IMapWinGISControlTiles2,
                    E_INVALIDARG);
            }
            const HRESULT conversion =
                BstrToUtf8(entry.first, *entry.second);
            if (FAILED(conversion))
            {
                return SetControlComErrorInfo(
                    "A tile provider string argument is not valid UTF-8.",
                    IID_IMapWinGISControlTiles2,
                    conversion);
            }
        }
        // Optional strings: a null BSTR means "none".
        for (const auto& entry : {
                 std::pair{attribution, &attributionText},
                 std::pair{attributionUrl, &attributionLink}})
        {
            if (entry.first == nullptr)
            {
                continue;
            }
            const HRESULT conversion =
                BstrToUtf8(entry.first, *entry.second);
            if (FAILED(conversion))
            {
                return SetControlComErrorInfo(
                    "A tile provider string argument is not valid UTF-8.",
                    IID_IMapWinGISControlTiles2,
                    conversion);
            }
        }
        if (epsg != 3857)
        {
            return SetControlComErrorInfo(
                "Custom template providers currently require EPSG:3857 "
                "(Web Mercator).",
                IID_IMapWinGISControlTiles2,
                E_INVALIDARG);
        }
        if (addressingScheme != TileAddressingXyz &&
            addressingScheme != TileAddressingTms)
        {
            return SetControlComErrorInfo(
                "The tile addressing scheme is not recognized.",
                IID_IMapWinGISControlTiles2,
                E_INVALIDARG);
        }

        mwg::TileProvider provider = mwg::TileProvider::WebMercator(
            std::move(providerId),
            std::move(providerName),
            std::move(templateText),
            "MapWinGIS6/6.0 (custom tile provider)",
            std::move(attributionText),
            std::move(attributionLink),
            addressingScheme == TileAddressingTms
                ? mwg::TileAddressingScheme::Tms
                : mwg::TileAddressingScheme::Xyz,
            minZoom,
            maxZoom);
        if (!_view.RegisterTileProvider(std::move(provider)))
        {
            return SetControlComErrorInfo(
                "A tile provider with the same id is already registered.",
                IID_IMapWinGISControlTiles2,
                E_INVALIDARG);
        }
        return S_OK;
    }
    catch (const mwg::InvalidArgument& error)
    {
        return SetControlComErrorInfo(
            error.what(),
            IID_IMapWinGISControlTiles2,
            E_INVALIDARG);
    }
    catch (const mwg::CoreError& error)
    {
        return SetControlComErrorInfo(
            error.what(),
            IID_IMapWinGISControlTiles2,
            E_FAIL);
    }
    catch (const std::bad_alloc&)
    {
        return SetControlComErrorInfo(
            "Out of memory while registering the tile provider.",
            IID_IMapWinGISControlTiles2,
            E_OUTOFMEMORY);
    }
    catch (...)
    {
        return SetControlComErrorInfo(
            "An unexpected error occurred while registering the tile provider.",
            IID_IMapWinGISControlTiles2,
            E_UNEXPECTED);
    }
}

STDMETHODIMP CMapWinGISControl::get_TileZoomMin(LONG* const zoom)
{
    if (zoom == nullptr)
    {
        return SetControlComErrorInfo(
            "The minimum tile zoom output pointer is null.",
            IID_IMapWinGISControlTiles2,
            E_POINTER);
    }
    const auto& options = _view.GetTileLayerOptions();
    *zoom = options.minimumLevel.has_value()
        ? static_cast<LONG>(*options.minimumLevel)
        : -1;
    return S_OK;
}

STDMETHODIMP CMapWinGISControl::put_TileZoomMin(const LONG zoom)
{
    if (zoom < -1)
    {
        return SetControlComErrorInfo(
            "The minimum tile zoom must be -1 or a non-negative level.",
            IID_IMapWinGISControlTiles2,
            E_INVALIDARG);
    }
    const auto& options = _view.GetTileLayerOptions();
    try
    {
        if (_view.SetTileZoomRange(
                zoom == -1 ? std::optional<int>{} : std::optional<int>{zoom},
                options.maximumLevel))
        {
            InvalidateLayerCache();
            FireViewChange();
        }
        return S_OK;
    }
    catch (const mwg::InvalidArgument& error)
    {
        return SetControlComErrorInfo(
            error.what(),
            IID_IMapWinGISControlTiles2,
            E_INVALIDARG);
    }
    catch (...)
    {
        return SetControlComErrorInfo(
            "An unexpected error occurred while setting the minimum tile zoom.",
            IID_IMapWinGISControlTiles2,
            E_UNEXPECTED);
    }
}

STDMETHODIMP CMapWinGISControl::get_TileZoomMax(LONG* const zoom)
{
    if (zoom == nullptr)
    {
        return SetControlComErrorInfo(
            "The maximum tile zoom output pointer is null.",
            IID_IMapWinGISControlTiles2,
            E_POINTER);
    }
    const auto& options = _view.GetTileLayerOptions();
    *zoom = options.maximumLevel.has_value()
        ? static_cast<LONG>(*options.maximumLevel)
        : -1;
    return S_OK;
}

STDMETHODIMP CMapWinGISControl::put_TileZoomMax(const LONG zoom)
{
    if (zoom < -1)
    {
        return SetControlComErrorInfo(
            "The maximum tile zoom must be -1 or a non-negative level.",
            IID_IMapWinGISControlTiles2,
            E_INVALIDARG);
    }
    const auto& options = _view.GetTileLayerOptions();
    try
    {
        if (_view.SetTileZoomRange(
                options.minimumLevel,
                zoom == -1 ? std::optional<int>{} : std::optional<int>{zoom}))
        {
            InvalidateLayerCache();
            FireViewChange();
        }
        return S_OK;
    }
    catch (const mwg::InvalidArgument& error)
    {
        return SetControlComErrorInfo(
            error.what(),
            IID_IMapWinGISControlTiles2,
            E_INVALIDARG);
    }
    catch (...)
    {
        return SetControlComErrorInfo(
            "An unexpected error occurred while setting the maximum tile zoom.",
            IID_IMapWinGISControlTiles2,
            E_UNEXPECTED);
    }
}

STDMETHODIMP CMapWinGISControl::DrainDiagnosticMessages(
    SAFEARRAY** const messages)
{
    if (messages == nullptr)
    {
        return SetControlComErrorInfo(
            "The diagnostic messages output pointer is null.",
            IID_IMapWinGISControlDiagnostics,
            E_POINTER);
    }
    *messages = nullptr;
    try
    {
        const HRESULT result = CreateDiagnosticStringArray(
            _view.DrainDiagnostics(), messages);
        if (FAILED(result))
        {
            return SetControlComErrorInfo(
                "The diagnostic messages could not be marshalled to COM.",
                IID_IMapWinGISControlDiagnostics,
                result);
        }
        return S_OK;
    }
    catch (const std::bad_alloc&)
    {
        return SetControlComErrorInfo(
            "Out of memory while draining diagnostic messages.",
            IID_IMapWinGISControlDiagnostics,
            E_OUTOFMEMORY);
    }
    catch (const std::exception& exception)
    {
        return SetControlComErrorInfo(
            exception.what(),
            IID_IMapWinGISControlDiagnostics,
            E_FAIL);
    }
    catch (...)
    {
        return SetControlComErrorInfo(
            "An unexpected error occurred while draining diagnostic messages.",
            IID_IMapWinGISControlDiagnostics,
            E_UNEXPECTED);
    }
}

STDMETHODIMP CMapWinGISControl::ClearDiagnosticMessages()
{
    _view.ClearDiagnostics();
    return S_OK;
}

STDMETHODIMP CMapWinGISControl::LogDiagnostic(BSTR const message)
{
    if (message == nullptr)
    {
        return SetControlComErrorInfo(
            "The diagnostic message is null.",
            IID_IMapWinGISControlDiagnostics,
            E_INVALIDARG);
    }
    try
    {
        std::string value;
        const HRESULT result = BstrToUtf8(message, value);
        if (FAILED(result))
        {
            return SetControlComErrorInfo(
                "The diagnostic message is not valid UTF-8.",
                IID_IMapWinGISControlDiagnostics,
                result);
        }
        _view.LogDiagnostic(value);
        return S_OK;
    }
    catch (const std::bad_alloc&)
    {
        return SetControlComErrorInfo(
            "Out of memory while logging a diagnostic message.",
            IID_IMapWinGISControlDiagnostics,
            E_OUTOFMEMORY);
    }
    catch (const std::exception& exception)
    {
        return SetControlComErrorInfo(
            exception.what(),
            IID_IMapWinGISControlDiagnostics,
            E_FAIL);
    }
    catch (...)
    {
        return SetControlComErrorInfo(
            "An unexpected error occurred while logging a diagnostic message.",
            IID_IMapWinGISControlDiagnostics,
            E_UNEXPECTED);
    }
}

STDMETHODIMP CMapWinGISControl::ReprojectLayer(const LONGLONG layerId)
{
    mwg::LayerId id{};
    if (FAILED(ToLayerId(layerId, id)))
    {
        return SetControlComErrorInfo(
            "Layer ID must be positive.",
            IID_IMapWinGISControlProjection,
            E_INVALIDARG);
    }
    const mwg::MapLayer* const layer = _view.GetMap().FindLayer(id);
    if (layer == nullptr)
    {
        return SetControlComErrorInfo(
            "Layer ID was not found.",
            IID_IMapWinGISControlProjection,
            E_INVALIDARG);
    }
    const std::optional<mwg::Projection>& mapProjection =
        _view.GetMap().Projection();
    if (!mapProjection.has_value())
    {
        return SetControlComErrorInfo(
            "The map projection is unknown.",
            IID_IMapWinGISControlProjection,
            E_INVALIDARG);
    }
    const std::optional<mwg::Projection> previousDisplay =
        layer->DisplayProjection();
    try
    {
        if (!_view.SetLayerDisplayProjection(id, *mapProjection))
        {
            return S_OK;
        }
        try
        {
            (void)_view.FitToMap();
        }
        catch (...)
        {
            if (previousDisplay.has_value())
            {
                (void)_view.SetLayerDisplayProjection(id, *previousDisplay);
            }
            else
            {
                (void)_view.ClearLayerDisplayProjection(id);
            }
            throw;
        }
        _renderer.InvalidateSceneCache();
        PrepareFillMeshesInBackground();
        InvalidateLayerCache();
        FireViewChange();
        return S_OK;
    }
    catch (const std::bad_alloc&)
    {
        return SetControlComErrorInfo(
            "Out of memory while reprojecting the layer.",
            IID_IMapWinGISControlProjection,
            E_OUTOFMEMORY);
    }
    catch (const mwg::InvalidArgument& exception)
    {
        return SetControlComErrorInfo(
            exception.what(),
            IID_IMapWinGISControlProjection,
            E_INVALIDARG);
    }
    catch (const std::exception& exception)
    {
        return SetControlComErrorInfo(
            exception.what(),
            IID_IMapWinGISControlProjection,
            E_FAIL);
    }
    catch (...)
    {
        return SetControlComErrorInfo(
            "An unexpected error occurred while reprojecting the layer.",
            IID_IMapWinGISControlProjection,
            E_UNEXPECTED);
    }
}

STDMETHODIMP CMapWinGISControl::ClearLayerReprojection(
    const LONGLONG layerId)
{
    mwg::LayerId id{};
    if (FAILED(ToLayerId(layerId, id)))
    {
        return SetControlComErrorInfo(
            "Layer ID must be positive.",
            IID_IMapWinGISControlProjection,
            E_INVALIDARG);
    }
    if (_view.GetMap().FindLayer(id) == nullptr)
    {
        return SetControlComErrorInfo(
            "Layer ID was not found.",
            IID_IMapWinGISControlProjection,
            E_INVALIDARG);
    }
    const std::optional<mwg::Projection> previousDisplay =
        _view.GetMap().FindLayer(id)->DisplayProjection();
    try
    {
        if (!_view.ClearLayerDisplayProjection(id))
        {
            return S_OK;
        }
        try
        {
            (void)_view.FitToMap();
        }
        catch (...)
        {
            (void)_view.SetLayerDisplayProjection(id, *previousDisplay);
            throw;
        }
        _renderer.InvalidateSceneCache();
        PrepareFillMeshesInBackground();
        InvalidateLayerCache();
        FireViewChange();
        return S_OK;
    }
    catch (const std::bad_alloc&)
    {
        return SetControlComErrorInfo(
            "Out of memory while clearing layer reprojection.",
            IID_IMapWinGISControlProjection,
            E_OUTOFMEMORY);
    }
    catch (const std::exception& exception)
    {
        return SetControlComErrorInfo(
            exception.what(),
            IID_IMapWinGISControlProjection,
            E_FAIL);
    }
    catch (...)
    {
        return SetControlComErrorInfo(
            "An unexpected error occurred while clearing layer reprojection.",
            IID_IMapWinGISControlProjection,
            E_UNEXPECTED);
    }
}

STDMETHODIMP CMapWinGISControl::BeginLoadVectorDataset(
    BSTR path,
    LONGLONG* operationId)
{
    if (operationId == nullptr)
    {
        return SetControlComErrorInfo(
            "The operation ID output pointer is null.",
            IID_IMapWinGISControl5,
            E_POINTER);
    }
    *operationId = 0;
    if (path == nullptr)
    {
        return SetControlComErrorInfo(
            "The dataset path is null.",
            IID_IMapWinGISControl5,
            E_INVALIDARG);
    }

    const UINT pathLength = ::SysStringLen(path);
    if (pathLength == 0)
    {
        return SetControlComErrorInfo(
            "The dataset path is empty.",
            IID_IMapWinGISControl5,
            E_INVALIDARG);
    }

    try
    {
        const std::wstring pathText(path, static_cast<std::size_t>(pathLength));
        if (pathText.find(L'\0') != std::wstring::npos)
        {
            return SetControlComErrorInfo(
                "The dataset path contains an embedded null character.",
                IID_IMapWinGISControl5,
                E_INVALIDARG);
        }

        const HRESULT windowResult = _gdalEvents.EnsureDispatchWindow();
        if (FAILED(windowResult))
        {
            return SetControlComErrorInfo(
                "The GDAL notification window could not be created.",
                IID_IMapWinGISControl5,
                windowResult);
        }

        auto state = std::make_shared<VectorLoadState>();
        _vectorLoadOperations.reserve(_vectorLoadOperations.size() + 1);
        const auto [placeholder, inserted] =
            _vectorLoadOperations.emplace(0, state);
        if (!inserted)
        {
            return SetControlComErrorInfo(
                "A vector dataset load is already being prepared.",
                IID_IMapWinGISControl5,
                E_UNEXPECTED);
        }

        std::uint64_t id = 0;
        try
        {
            const std::filesystem::path datasetPath(pathText);
            id = _gdalEvents.BeginWork(
                [state, datasetPath](
                    mwg::GdalCancellationToken& cancellation,
                    const mwg::activex::GdalOperationDispatcher::ProgressCallback&)
                {
                    mwg::activex::GdalOperationSnapshot result;
                    if (cancellation.IsCancellationRequested())
                    {
                        result.cancelled = true;
                        result.summary = "Vector dataset loading was cancelled.";
                        return result;
                    }

                    try
                    {
                        const auto preparationHook =
                            g_vectorPreparationHook.load(std::memory_order_acquire);
                        void* const preparationContext =
                            g_vectorPreparationContext.load(std::memory_order_relaxed);
                        struct PreparationFinishedNotification final
                        {
                            VectorPreparationHook hook;
                            void* context;

                            ~PreparationFinishedNotification()
                            {
                                if (hook != nullptr)
                                {
                                    hook(context, true);
                                }
                            }
                        } preparationFinished{preparationHook, preparationContext};
                        if (preparationHook != nullptr)
                        {
                            preparationHook(preparationContext, false);
                        }

                        PreparedVectorDataset prepared =
                            PrepareVectorDataset(datasetPath);
                        if (cancellation.IsCancellationRequested())
                        {
                            result.cancelled = true;
                            result.summary =
                                "Vector dataset loading was cancelled.";
                            return result;
                        }

                        state->dataset = std::move(prepared.dataset);
                        state->scene = std::move(prepared.scene);
                        state->featureCount = prepared.featureCount;
                        result.succeeded = true;
                        result.summary = "Vector dataset loaded.";
                        return result;
                    }
                    catch (const std::bad_alloc&)
                    {
                        throw;
                    }
                    catch (const std::exception& exception)
                    {
                        result.summary = exception.what();
                        result.diagnostics = result.summary;
                        return result;
                    }
                    catch (...)
                    {
                        result.summary =
                            "An unexpected error occurred while loading the vector dataset.";
                        result.diagnostics = result.summary;
                        return result;
                    }
                });
        }
        catch (...)
        {
            _vectorLoadOperations.erase(placeholder);
            throw;
        }

        auto operation = _vectorLoadOperations.extract(placeholder);
        operation.key() = id;
        _vectorLoadOperations.insert(std::move(operation));
        *operationId = static_cast<LONGLONG>(id);
        return S_OK;
    }
    catch (const std::bad_alloc&)
    {
        return SetControlComErrorInfo(
            "Out of memory while starting the vector dataset load.",
            IID_IMapWinGISControl5,
            E_OUTOFMEMORY);
    }
    catch (const std::exception& exception)
    {
        return SetControlComErrorInfo(
            exception.what(),
            IID_IMapWinGISControl5,
            E_FAIL);
    }
    catch (...)
    {
        return SetControlComErrorInfo(
            "An unexpected error occurred while starting the vector dataset load.",
            IID_IMapWinGISControl5,
            E_UNEXPECTED);
    }
}

STDMETHODIMP CMapWinGISControl::CancelLoadVectorDataset(
    const LONGLONG operationId)
{
    if (operationId <= 0)
    {
        return SetControlComErrorInfo(
            "The vector load operation ID must be positive.",
            IID_IMapWinGISControl5,
            E_INVALIDARG);
    }

    const auto found = _vectorLoadOperations.find(
        static_cast<std::uint64_t>(operationId));
    if (found == _vectorLoadOperations.end())
    {
        return SetControlComErrorInfo(
            "The vector load operation ID was not found.",
            IID_IMapWinGISControl5,
            E_INVALIDARG);
    }
    switch (_gdalEvents.Cancel(static_cast<std::uint64_t>(operationId)))
    {
    case mwg::activex::GdalCancelResult::Requested:
        return S_OK;
    case mwg::activex::GdalCancelResult::Completed:
        if (!found->second->committed)
        {
            try
            {
                const mwg::activex::GdalOperationLookup completed =
                    _gdalEvents.GetResultForDelivery(
                        static_cast<std::uint64_t>(operationId));
                if (completed.status == mwg::activex::GdalEndResult::Ended &&
                    completed.result.has_value() &&
                    completed.result->succeeded &&
                    !completed.result->cancelled)
                {
                    found->second->cancelRequestedOnOwner = true;
                    return S_OK;
                }
            }
            catch (const std::bad_alloc&)
            {
                return SetControlComErrorInfo(
                    "Out of memory while checking the vector load result.",
                    IID_IMapWinGISControl5,
                    E_OUTOFMEMORY);
            }
            catch (...)
            {
                return SetControlComErrorInfo(
                    "The vector load result could not be checked.",
                    IID_IMapWinGISControl5,
                    E_FAIL);
            }
        }
        return S_FALSE;
    case mwg::activex::GdalCancelResult::AlreadyRequested:
        return S_FALSE;
    case mwg::activex::GdalCancelResult::NotFound:
    default:
        return SetControlComErrorInfo(
            "The vector load operation ID was not found.",
            IID_IMapWinGISControl5,
            E_INVALIDARG);
    }
}

STDMETHODIMP CMapWinGISControl::EndLoadVectorDataset(
    const LONGLONG operationId,
    VARIANT_BOOL* succeeded,
    VARIANT_BOOL* cancelled,
    LONGLONG* layerId,
    BSTR* summary,
    BSTR* diagnostics)
{
    if (succeeded == nullptr || cancelled == nullptr || layerId == nullptr ||
        summary == nullptr || diagnostics == nullptr)
    {
        return SetControlComErrorInfo(
            "One or more vector load result output pointers are null.",
            IID_IMapWinGISControl5,
            E_POINTER);
    }
    *succeeded = VARIANT_FALSE;
    *cancelled = VARIANT_FALSE;
    *layerId = 0;
    *summary = nullptr;
    *diagnostics = nullptr;
    if (operationId <= 0)
    {
        return SetControlComErrorInfo(
            "The vector load operation ID must be positive.",
            IID_IMapWinGISControl5,
            E_INVALIDARG);
    }

    DispatchGdalNotifications(this);

    const auto found = _vectorLoadOperations.find(
        static_cast<std::uint64_t>(operationId));
    if (found == _vectorLoadOperations.end())
    {
        return SetControlComErrorInfo(
            "The vector load operation ID was not found.",
            IID_IMapWinGISControl5,
            E_INVALIDARG);
    }
    if (!found->second->ownerFinalized)
    {
        return SetControlComErrorInfo(
            "The vector load has not finished or is still delivering events.",
            IID_IMapWinGISControl5,
            E_PENDING);
    }

    const std::shared_ptr<VectorLoadState> state = found->second;
    mwg::activex::GdalOperationLookup lookup;
    try
    {
        lookup = _gdalEvents.GetResult(static_cast<std::uint64_t>(operationId));
    }
    catch (const std::bad_alloc&)
    {
        return SetControlComErrorInfo(
            "Out of memory while retrieving the vector load result.",
            IID_IMapWinGISControl5,
            E_OUTOFMEMORY);
    }
    catch (const std::exception& exception)
    {
        return SetControlComErrorInfo(
            exception.what(),
            IID_IMapWinGISControl5,
            E_FAIL);
    }
    catch (...)
    {
        return SetControlComErrorInfo(
            "An unexpected error occurred while retrieving the vector load result.",
            IID_IMapWinGISControl5,
            E_UNEXPECTED);
    }

    if (lookup.status == mwg::activex::GdalEndResult::Pending)
    {
        return SetControlComErrorInfo(
            "The vector load has not finished or is still delivering events.",
            IID_IMapWinGISControl5,
            E_PENDING);
    }
    if (lookup.status != mwg::activex::GdalEndResult::Ended ||
        !lookup.result.has_value())
    {
        _vectorLoadOperations.erase(found);
        return SetControlComErrorInfo(
            "The vector load operation ID was not found.",
            IID_IMapWinGISControl5,
            E_INVALIDARG);
    }

    const auto& value = *lookup.result;
    BSTR summaryText = nullptr;
    BSTR diagnosticText = nullptr;
    HRESULT result = ResultMarshallingTestFailure(1);
    if (SUCCEEDED(result))
    {
        result = DiagnosticToBstr(value.summary, &summaryText);
    }
    if (SUCCEEDED(result))
    {
        result = ResultMarshallingTestFailure(2);
    }
    if (SUCCEEDED(result))
    {
        result = DiagnosticToBstr(value.diagnostics, &diagnosticText);
    }
    if (FAILED(result))
    {
        ::SysFreeString(summaryText);
        ::SysFreeString(diagnosticText);
        return SetControlComErrorInfo(
            "The completed vector load result could not be marshalled to COM.",
            IID_IMapWinGISControl5,
            result);
    }

    mwg::activex::GdalOperationLookup consumed;
    try
    {
        consumed = _gdalEvents.End(static_cast<std::uint64_t>(operationId));
    }
    catch (const std::bad_alloc&)
    {
        ::SysFreeString(summaryText);
        ::SysFreeString(diagnosticText);
        return SetControlComErrorInfo(
            "Out of memory while retrieving the vector load result.",
            IID_IMapWinGISControl5,
            E_OUTOFMEMORY);
    }
    catch (const std::exception& exception)
    {
        ::SysFreeString(summaryText);
        ::SysFreeString(diagnosticText);
        return SetControlComErrorInfo(
            exception.what(),
            IID_IMapWinGISControl5,
            E_FAIL);
    }
    catch (...)
    {
        ::SysFreeString(summaryText);
        ::SysFreeString(diagnosticText);
        return SetControlComErrorInfo(
            "An unexpected error occurred while retrieving the vector load result.",
            IID_IMapWinGISControl5,
            E_UNEXPECTED);
    }
    if (consumed.status == mwg::activex::GdalEndResult::Pending)
    {
        ::SysFreeString(summaryText);
        ::SysFreeString(diagnosticText);
        return SetControlComErrorInfo(
            "The vector load has not finished or is still delivering events.",
            IID_IMapWinGISControl5,
            E_PENDING);
    }
    if (consumed.status != mwg::activex::GdalEndResult::Ended ||
        !consumed.result.has_value())
    {
        ::SysFreeString(summaryText);
        ::SysFreeString(diagnosticText);
        _vectorLoadOperations.erase(operationId);
        return SetControlComErrorInfo(
            "The vector load operation ID was not found.",
            IID_IMapWinGISControl5,
            E_INVALIDARG);
    }

    _vectorLoadOperations.erase(operationId);
    *succeeded = value.succeeded ? VARIANT_TRUE : VARIANT_FALSE;
    *cancelled = value.cancelled ? VARIANT_TRUE : VARIANT_FALSE;
    *layerId = state->committed ? state->layerId : 0;
    *summary = summaryText;
    *diagnostics = diagnosticText;
    return S_OK;
}

void CMapWinGISControl::CompleteVectorLoad(
    void* const context,
    const std::uint64_t operationId) noexcept
{
    static_cast<CMapWinGISControl*>(context)->CompleteVectorLoad(operationId);
}

void CMapWinGISControl::CompleteVectorLoad(
    const std::uint64_t operationId) noexcept
{
    ATL::CComPtr<CMapWinGISControl> lifetime(this);
    const auto found = _vectorLoadOperations.find(operationId);
    if (found == _vectorLoadOperations.end())
    {
        return;
    }
    // Own the state: FireViewChange and other host callbacks can re-enter the
    // control (for example Close or EndLoadVectorDataset) and erase this entry,
    // so neither the iterator nor a reference into the map may be used later.
    const std::shared_ptr<VectorLoadState> state = found->second;
    if (state->committed)
    {
        return;
    }

    struct OwnerFinalizationGuard final
    {
        bool& finalized;

        ~OwnerFinalizationGuard()
        {
            finalized = true;
        }
    } ownerFinalization{state->ownerFinalized};

    const std::size_t firstPendingChange = _pendingLayerChanges.size();
    mwg::activex::GdalOperationSnapshot result;
    try
    {
        const mwg::activex::GdalOperationLookup completed =
            _gdalEvents.GetResultForDelivery(operationId);
        if (completed.status != mwg::activex::GdalEndResult::Ended ||
            !completed.result.has_value())
        {
            return;
        }
        result = *completed.result;
        if (state->cancelRequestedOnOwner)
        {
            result.succeeded = false;
            result.cancelled = true;
            result.summary = "Vector dataset loading was cancelled.";
            result.diagnostics.clear();
            state->dataset.reset();
            state->scene = {};
            state->featureCount = 0;
            _gdalEvents.UpdateCompletedResult(operationId, std::move(result));
            return;
        }
        if (result.cancelled)
        {
            result.succeeded = false;
            result.summary = "Vector dataset loading was cancelled.";
            result.diagnostics.clear();
            state->dataset.reset();
            state->scene = {};
            state->featureCount = 0;
            _gdalEvents.UpdateCompletedResult(operationId, std::move(result));
            return;
        }
        if (!result.succeeded)
        {
            state->dataset.reset();
            state->scene = {};
            state->featureCount = 0;
            return;
        }

        if (state->featureCount >
            std::numeric_limits<LONGLONG>::max() - _featureCount)
        {
            throw mwg::CoreError("Map feature count is out of range");
        }
        const std::optional<mwg::Projection> previousProjection =
            _view.GetMap().Projection();
        const mwg::LayerId id = _view.AddLayer(
            std::move(state->dataset),
            std::move(state->scene));
        LONGLONG convertedId = 0;
        if (FAILED(CopyLayerId(id, &convertedId)))
        {
            (void)_view.RollbackLayerAdd(id, previousProjection);
            throw mwg::CoreError("The layer ID could not be represented as a COM integer.");
        }
        try
        {
            (void)_view.FitToMap();
        }
        catch (...)
        {
            (void)_view.RollbackLayerAdd(id, previousProjection);
            throw;
        }

        try
        {
            if (!_layerFeatureCounts.emplace(
                    id.value, state->featureCount).second)
            {
                throw mwg::CoreError(
                    "The committed layer feature count already exists.");
            }
        }
        catch (...)
        {
            (void)_view.RollbackLayerAdd(id, previousProjection);
            throw;
        }
        _featureCount += state->featureCount;
        state->layerId = convertedId;
        state->committed = true;
        state->featureCount = 0;
        PrepareFillMeshesInBackground();
        InvalidateLayerCache();
        FireViewChange();
        FlushLayerChanges();
    }
    catch (const std::bad_alloc&)
    {
        DiscardLayerChanges(firstPendingChange);
        result.succeeded = false;
        result.cancelled = false;
        result.summary.clear();
        result.diagnostics.clear();
        try
        {
            result.summary = "Out of memory while committing the vector dataset.";
            result.diagnostics = result.summary;
        }
        catch (...)
        {
        }
        state->dataset.reset();
        state->scene = {};
        state->featureCount = 0;
        try
        {
            _gdalEvents.UpdateCompletedResult(operationId, std::move(result));
        }
        catch (...)
        {
            ::OutputDebugStringW(
                L"MapWinGIS: unable to retain the vector load commit failure.\n");
        }
    }
    catch (const std::exception& exception)
    {
        DiscardLayerChanges(firstPendingChange);
        result.succeeded = false;
        result.cancelled = false;
        try
        {
            result.summary = exception.what();
            result.diagnostics = result.summary;
        }
        catch (...)
        {
            result.summary.clear();
            result.diagnostics.clear();
        }
        state->dataset.reset();
        state->scene = {};
        state->featureCount = 0;
        try
        {
            _gdalEvents.UpdateCompletedResult(operationId, std::move(result));
        }
        catch (...)
        {
            ::OutputDebugStringW(
                L"MapWinGIS: unable to retain the vector load commit failure.\n");
        }
    }
    catch (...)
    {
        DiscardLayerChanges(firstPendingChange);
        result.succeeded = false;
        result.cancelled = false;
        try
        {
            result.summary =
                "An unexpected error occurred while committing the vector dataset.";
            result.diagnostics = result.summary;
        }
        catch (...)
        {
            result.summary.clear();
            result.diagnostics.clear();
        }
        state->dataset.reset();
        state->scene = {};
        state->featureCount = 0;
        try
        {
            _gdalEvents.UpdateCompletedResult(operationId, std::move(result));
        }
        catch (...)
        {
            ::OutputDebugStringW(
                L"MapWinGIS: unable to retain the vector load commit failure.\n");
        }
    }
}

HRESULT CMapWinGISControl::LoadVectorDatasetImpl(
    BSTR path,
    LONGLONG* layerId,
    REFIID sourceIid)
{
    ATL::CComPtr<CMapWinGISControl> lifetime(this);
    const std::size_t firstPendingChange = _pendingLayerChanges.size();
    if (path == nullptr)
    {
        return SetControlComErrorInfo("The dataset path is null.", sourceIid, E_INVALIDARG);
    }

    const UINT pathLength = ::SysStringLen(path);
    if (pathLength == 0)
    {
        return SetControlComErrorInfo("The dataset path is empty.", sourceIid, E_INVALIDARG);
    }

    try
    {
        const std::wstring pathText(path, static_cast<std::size_t>(pathLength));
        if (pathText.find(L'\0') != std::wstring::npos)
        {
            return SetControlComErrorInfo("The dataset path contains an embedded null character.", sourceIid, E_INVALIDARG);
        }

        // Validate before AddLayer can auto-fit or schedule a pending fit.
        PreparedVectorDataset prepared =
            PrepareVectorDataset(std::filesystem::path(pathText));
        if (prepared.featureCount >
            std::numeric_limits<LONGLONG>::max() - _featureCount)
        {
            throw mwg::CoreError("Map feature count is out of range");
        }

        const std::optional<mwg::Projection> previousProjection =
            _view.GetMap().Projection();
        const mwg::LayerId id = _view.AddLayer(
            std::move(prepared.dataset),
            std::move(prepared.scene));
        LONGLONG convertedId = 0;
        if (layerId != nullptr && FAILED(CopyLayerId(id, &convertedId)))
        {
            (void)_view.RollbackLayerAdd(id, previousProjection);
            DiscardLayerChanges(firstPendingChange);
            return SetControlComErrorInfo("The layer ID could not be represented as a COM integer.", sourceIid, E_UNEXPECTED);
        }
        try
        {
            // Fit the combined extent so the newly added layer is visible.
            (void)_view.FitToMap();
        }
        catch (...)
        {
            (void)_view.RollbackLayerAdd(id, previousProjection);
            throw;
        }

        try
        {
            if (!_layerFeatureCounts.emplace(
                    id.value, prepared.featureCount).second)
            {
                throw mwg::CoreError(
                    "The committed layer feature count already exists.");
            }
        }
        catch (...)
        {
            (void)_view.RollbackLayerAdd(id, previousProjection);
            throw;
        }
        _featureCount += prepared.featureCount;
        if (layerId != nullptr)
        {
            *layerId = convertedId;
        }
        PrepareFillMeshesInBackground();
        InvalidateLayerCache();
        FireViewChange();
        FlushLayerChanges();
        return S_OK;
    }
    catch (const std::bad_alloc&)
    {
        DiscardLayerChanges(firstPendingChange);
        return SetControlComErrorInfo("Out of memory while loading the vector dataset.", sourceIid, E_OUTOFMEMORY);
    }
    catch (const std::exception& exception)
    {
        DiscardLayerChanges(firstPendingChange);
        return SetControlComErrorInfo(exception.what(), sourceIid, E_FAIL);
    }
    catch (...)
    {
        DiscardLayerChanges(firstPendingChange);
        return SetControlComErrorInfo("An unexpected error occurred while loading the vector dataset.", sourceIid, E_UNEXPECTED);
    }
}

STDMETHODIMP CMapWinGISControl::ClearLayers()
{
    ATL::CComPtr<CMapWinGISControl> lifetime(this);
    if (_view.ClearLayers())
    {
        _featureCount = 0;
        _layerFeatureCounts.clear();
        InvalidateLayerCache();
        FireViewChange();
    }
    _renderer.InvalidateSceneCache();
    FlushLayerChanges();
    return S_OK;
}

STDMETHODIMP CMapWinGISControl::get_LayerLoaded(VARIANT_BOOL* loaded)
{
    if (loaded == nullptr)
    {
        return SetControlComErrorInfo("The loaded output pointer is null.", IID_IMapWinGISControl, E_POINTER);
    }

    *loaded = _view.GetMap().LayerCount() > 0 ? VARIANT_TRUE : VARIANT_FALSE;
    return S_OK;
}

STDMETHODIMP CMapWinGISControl::get_FeatureCount(LONGLONG* count)
{
    if (count == nullptr)
    {
        return SetControlComErrorInfo("The feature count output pointer is null.", IID_IMapWinGISControl, E_POINTER);
    }

    *count = _featureCount;
    return S_OK;
}

STDMETHODIMP CMapWinGISControl::get_RenderingBackend(BSTR* backend)
{
    if (backend == nullptr) return SetControlComErrorInfo("The rendering backend output pointer is null.", IID_IMapWinGISControl2, E_POINTER);
    const HRESULT result = CopyToBstr(BackendName(_renderer.GetActiveBackend()), backend);
    return FAILED(result) ? SetControlComErrorInfo("The rendering backend could not be returned.", IID_IMapWinGISControl2, result) : result;
}

STDMETHODIMP CMapWinGISControl::get_RenderingStatus(BSTR* status)
{
    if (status == nullptr) return SetControlComErrorInfo("The rendering status output pointer is null.", IID_IMapWinGISControl2, E_POINTER);
    const HRESULT result = CopyToBstr(_renderer.GetDiagnostic(), status);
    return FAILED(result) ? SetControlComErrorInfo("The rendering status could not be returned.", IID_IMapWinGISControl2, result) : result;
}

STDMETHODIMP CMapWinGISControl::get_RenderingBackendPreference(BSTR* preference)
{
    if (preference == nullptr) return SetControlComErrorInfo("The rendering backend preference output pointer is null.", IID_IMapWinGISControl2, E_POINTER);
    const HRESULT result = CopyToBstr(PreferenceName(_renderer.GetPreference()), preference);
    return FAILED(result) ? SetControlComErrorInfo("The rendering backend preference could not be returned.", IID_IMapWinGISControl2, result) : result;
}

STDMETHODIMP CMapWinGISControl::put_RenderingBackendPreference(BSTR preference)
{
    if (preference == nullptr)
    {
        return SetControlComErrorInfo("The rendering backend preference is null.", IID_IMapWinGISControl2, E_INVALIDARG);
    }

    const UINT length = ::SysStringLen(preference);
    auto equals = [preference, length](const wchar_t* value, const int valueLength)
    {
        return length == static_cast<UINT>(valueLength) &&
            ::CompareStringOrdinal(
                preference,
                static_cast<int>(length),
                value,
                valueLength,
                TRUE) == CSTR_EQUAL;
    };

    const auto previousPreference = _renderer.GetPreference();
    if (equals(L"Automatic", 9))
    {
        _renderer.SetPreference(mwg::activex::VectorRenderBackendPreference::Automatic);
    }
    else if (equals(L"OpenGL", 6))
    {
        _renderer.SetPreference(mwg::activex::VectorRenderBackendPreference::OpenGL);
    }
    else if (equals(L"GDI", 3))
    {
        _renderer.SetPreference(mwg::activex::VectorRenderBackendPreference::Gdi);
    }
    else
    {
        return SetControlComErrorInfo("The rendering backend preference must be Automatic, OpenGL, or GDI.", IID_IMapWinGISControl2, E_INVALIDARG);
    }

    if (_renderer.GetPreference() != previousPreference)
    {
        SetDirty(TRUE);
    }
    if (_renderer.GetPreference() !=
        mwg::activex::VectorRenderBackendPreference::Gdi)
    {
        PrepareFillMeshesInBackground();
    }
    InvalidateLayerCache();
    FireViewChange();
    return S_OK;
}

STDMETHODIMP CMapWinGISControl::FitToMap()
{
    bool changed = false;
    const HRESULT result = RunViewOperation(
        [this]() { return _view.FitToMap(); },
        changed);
    if (SUCCEEDED(result) && changed)
    {
        InvalidateLayerCache();
        FireViewChange();
    }
    return result;
}

STDMETHODIMP CMapWinGISControl::ZoomIn(const DOUBLE factor)
{
    bool changed = false;
    const HRESULT result = RunViewOperation(
        [this, factor]() { return _view.ZoomIn(factor); },
        changed);
    if (SUCCEEDED(result) && changed)
    {
        InvalidateLayerCache();
        FireViewChange();
    }
    return result;
}

STDMETHODIMP CMapWinGISControl::ZoomOut(const DOUBLE factor)
{
    bool changed = false;
    const HRESULT result = RunViewOperation(
        [this, factor]() { return _view.ZoomOut(factor); },
        changed);
    if (SUCCEEDED(result) && changed)
    {
        InvalidateLayerCache();
        FireViewChange();
    }
    return result;
}

STDMETHODIMP CMapWinGISControl::Pan(
    const DOUBLE deltaX,
    const DOUBLE deltaY)
{
    bool changed = false;
    const HRESULT result = RunViewOperation(
        [this, deltaX, deltaY]() { return _view.Pan(deltaX, deltaY); },
        changed);
    if (SUCCEEDED(result) && changed)
    {
        InvalidateLayerCache();
        FireViewChange();
    }
    return result;
}

STDMETHODIMP CMapWinGISControl::ZoomAt(
    const DOUBLE x,
    const DOUBLE y,
    const DOUBLE factor)
{
    bool changed = false;
    const HRESULT result = RunViewOperation(
        [this, x, y, factor]()
        {
            return _view.ZoomAt({x, y}, factor);
        },
        changed);
    if (SUCCEEDED(result) && changed)
    {
        InvalidateLayerCache();
        FireViewChange();
    }
    return result;
}

STDMETHODIMP CMapWinGISControl::ZoomToLayer(const LONGLONG layerId)
{
    if (layerId <= 0)
    {
        return SetControlComErrorInfo("Layer ID must be positive", IID_IMapWinGISControl4, E_INVALIDARG);
    }
    const mwg::LayerId id{static_cast<std::uint64_t>(layerId)};
    if (_view.GetMap().FindLayer(id) == nullptr)
    {
        return SetControlComErrorInfo("Layer ID was not found", IID_IMapWinGISControl4, E_INVALIDARG);
    }

    bool changed = false;
    const HRESULT result = RunViewOperation(
        [this, id]() { return _view.ZoomToLayer(id); },
        changed);
    if (SUCCEEDED(result) && changed)
    {
        InvalidateLayerCache();
        FireViewChange();
    }
    return result;
}

STDMETHODIMP CMapWinGISControl::get_LayerCount(LONG* count)
{
    if (count == nullptr)
    {
        return SetControlComErrorInfo("The layer count output pointer is null.", IID_IMapWinGISControl4, E_POINTER);
    }
    *count = _view.GetMap().LayerCount();
    return S_OK;
}

STDMETHODIMP CMapWinGISControl::GetLayerId(
    const LONG index,
    LONGLONG* layerId)
{
    if (layerId == nullptr)
    {
        return SetControlComErrorInfo("The layer ID output pointer is null.", IID_IMapWinGISControl4, E_POINTER);
    }
    *layerId = 0;
    const mwg::Map& map = _view.GetMap();
    if (index < 0 || index >= map.LayerCount())
    {
        return SetControlComErrorInfo("The layer index is out of range.", IID_IMapWinGISControl4, E_INVALIDARG);
    }

    const HRESULT result = CopyLayerId(map.Layer(index).Id(), layerId);
    return FAILED(result)
        ? SetControlComErrorInfo("The layer ID could not be represented as a COM integer.", IID_IMapWinGISControl4, result)
        : S_OK;
}

STDMETHODIMP CMapWinGISControl::RemoveLayer(const LONGLONG layerId)
{
    ATL::CComPtr<CMapWinGISControl> lifetime(this);
    if (layerId <= 0)
    {
        return SetControlComErrorInfo(
            "Layer ID must be positive.",
            IID_IMapWinGISControl7,
            E_INVALIDARG);
    }
    const mwg::LayerId id{static_cast<std::uint64_t>(layerId)};
    const mwg::MapLayer* layer = _view.GetMap().FindLayer(id);
    if (layer == nullptr)
    {
        return SetControlComErrorInfo(
            "Layer ID was not found.",
            IID_IMapWinGISControl7,
            E_INVALIDARG);
    }

    try
    {
        const auto featureCount = _layerFeatureCounts.find(id.value);
        if (featureCount == _layerFeatureCounts.end())
        {
            return SetControlComErrorInfo(
                "The committed layer feature count was not found.",
                IID_IMapWinGISControl7,
                E_UNEXPECTED);
        }
        const LONGLONG removedFeatureCount = featureCount->second;
        if (!_view.RemoveLayer(id))
        {
            return SetControlComErrorInfo(
                "Layer ID was not found.",
                IID_IMapWinGISControl7,
                E_INVALIDARG);
        }
        _featureCount = (std::max)(
            0LL,
            _featureCount - removedFeatureCount);
        _layerFeatureCounts.erase(featureCount);
        _renderer.InvalidateLayerSceneCache(id);
        InvalidateLayerCache();
        FireViewChange();
        FlushLayerChanges();
        return S_OK;
    }
    catch (const std::exception& exception)
    {
        return SetControlComErrorInfo(
            exception.what(),
            IID_IMapWinGISControl7,
            E_FAIL);
    }
    catch (...)
    {
        return SetControlComErrorInfo(
            "An unexpected error occurred while removing the layer.",
            IID_IMapWinGISControl7,
            E_UNEXPECTED);
    }
}

STDMETHODIMP CMapWinGISControl::MoveLayer(
    const LONGLONG layerId,
    const LONG newPosition)
{
    ATL::CComPtr<CMapWinGISControl> lifetime(this);
    if (layerId <= 0)
    {
        return SetControlComErrorInfo(
            "Layer ID must be positive.",
            IID_IMapWinGISControl7,
            E_INVALIDARG);
    }
    const mwg::LayerId id{static_cast<std::uint64_t>(layerId)};
    if (_view.GetMap().FindLayer(id) == nullptr)
    {
        return SetControlComErrorInfo(
            "Layer ID was not found.",
            IID_IMapWinGISControl7,
            E_INVALIDARG);
    }
    if (newPosition < 0 || newPosition >= _view.GetMap().LayerCount())
    {
        return SetControlComErrorInfo(
            "The new layer position is out of range.",
            IID_IMapWinGISControl7,
            E_INVALIDARG);
    }

    try
    {
        if (_view.MoveLayer(id, static_cast<int>(newPosition)))
        {
            InvalidateLayerCache();
            FireViewChange();
            FlushLayerChanges();
        }
        return S_OK;
    }
    catch (const std::exception& exception)
    {
        return SetControlComErrorInfo(
            exception.what(),
            IID_IMapWinGISControl7,
            E_FAIL);
    }
}

STDMETHODIMP CMapWinGISControl::GetLayerName(
    const LONGLONG layerId,
    BSTR* name)
{
    if (name == nullptr)
    {
        return SetControlComErrorInfo(
            "The layer name output pointer is null.",
            IID_IMapWinGISControl7,
            E_POINTER);
    }
    *name = nullptr;
    if (layerId <= 0)
    {
        return SetControlComErrorInfo(
            "Layer ID must be positive.",
            IID_IMapWinGISControl7,
            E_INVALIDARG);
    }
    const mwg::MapLayer* layer =
        _view.GetMap().FindLayer(mwg::LayerId{static_cast<std::uint64_t>(layerId)});
    if (layer == nullptr)
    {
        return SetControlComErrorInfo(
            "Layer ID was not found.",
            IID_IMapWinGISControl7,
            E_INVALIDARG);
    }
    const HRESULT result = Utf8ToBstr(layer->Name(), name);
    return FAILED(result)
        ? SetControlComErrorInfo(
            "The layer name could not be converted to a BSTR.",
            IID_IMapWinGISControl7,
            result)
        : S_OK;
}

STDMETHODIMP CMapWinGISControl::SetLayerName(
    const LONGLONG layerId,
    BSTR name)
{
    if (layerId <= 0 || name == nullptr || ::SysStringLen(name) == 0)
    {
        return SetControlComErrorInfo(
            "Layer ID must be positive and the layer name must not be empty.",
            IID_IMapWinGISControl7,
            E_INVALIDARG);
    }
    const mwg::LayerId id{static_cast<std::uint64_t>(layerId)};
    if (_view.GetMap().FindLayer(id) == nullptr)
    {
        return SetControlComErrorInfo(
            "Layer ID was not found.",
            IID_IMapWinGISControl7,
            E_INVALIDARG);
    }

    try
    {
        std::string converted;
        const HRESULT conversion = BstrToUtf8(name, converted);
        if (FAILED(conversion))
        {
            return SetControlComErrorInfo(
                "The layer name could not be converted from a BSTR.",
                IID_IMapWinGISControl7,
                conversion);
        }
        (void)_view.SetLayerName(id, std::move(converted));
        FlushLayerChanges();
        return S_OK;
    }
    catch (const std::exception& exception)
    {
        return SetControlComErrorInfo(
            exception.what(),
            IID_IMapWinGISControl7,
            E_FAIL);
    }
}

STDMETHODIMP CMapWinGISControl::GetLayerVisible(
    const LONGLONG layerId,
    VARIANT_BOOL* visible)
{
    if (visible == nullptr)
    {
        return SetControlComErrorInfo(
            "The layer visibility output pointer is null.",
            IID_IMapWinGISControl7,
            E_POINTER);
    }
    *visible = VARIANT_FALSE;
    if (layerId <= 0)
    {
        return SetControlComErrorInfo(
            "Layer ID must be positive.",
            IID_IMapWinGISControl7,
            E_INVALIDARG);
    }
    const mwg::MapLayer* layer =
        _view.GetMap().FindLayer(mwg::LayerId{static_cast<std::uint64_t>(layerId)});
    if (layer == nullptr)
    {
        return SetControlComErrorInfo(
            "Layer ID was not found.",
            IID_IMapWinGISControl7,
            E_INVALIDARG);
    }
    *visible = layer->IsVisible() ? VARIANT_TRUE : VARIANT_FALSE;
    return S_OK;
}

STDMETHODIMP CMapWinGISControl::SetLayerVisible(
    const LONGLONG layerId,
    const VARIANT_BOOL visible)
{
    ATL::CComPtr<CMapWinGISControl> lifetime(this);
    if (layerId <= 0)
    {
        return SetControlComErrorInfo(
            "Layer ID must be positive.",
            IID_IMapWinGISControl7,
            E_INVALIDARG);
    }
    if (visible != VARIANT_TRUE && visible != VARIANT_FALSE)
    {
        return SetControlComErrorInfo(
            "Layer visibility must be VARIANT_TRUE or VARIANT_FALSE.",
            IID_IMapWinGISControl7,
            E_INVALIDARG);
    }
    const mwg::LayerId id{static_cast<std::uint64_t>(layerId)};
    if (_view.GetMap().FindLayer(id) == nullptr)
    {
        return SetControlComErrorInfo(
            "Layer ID was not found.",
            IID_IMapWinGISControl7,
            E_INVALIDARG);
    }
    if (_view.SetLayerVisible(id, visible == VARIANT_TRUE))
    {
        InvalidateLayerCache();
        FireViewChange();
        FlushLayerChanges();
    }
    return S_OK;
}

STDMETHODIMP CMapWinGISControl::GetLayerPosition(
    const LONGLONG layerId,
    LONG* position)
{
    if (position == nullptr)
    {
        return SetControlComErrorInfo(
            "The layer position output pointer is null.",
            IID_IMapWinGISControl7,
            E_POINTER);
    }
    *position = -1;
    if (layerId <= 0)
    {
        return SetControlComErrorInfo(
            "Layer ID must be positive.",
            IID_IMapWinGISControl7,
            E_INVALIDARG);
    }
    const std::optional<int> found = _view.GetMap().LayerPosition(
        mwg::LayerId{static_cast<std::uint64_t>(layerId)});
    if (!found.has_value())
    {
        return SetControlComErrorInfo(
            "Layer ID was not found.",
            IID_IMapWinGISControl7,
            E_INVALIDARG);
    }
    *position = static_cast<LONG>(*found);
    return S_OK;
}

STDMETHODIMP CMapWinGISControl::GetLayerGeometryType(
    const LONGLONG layerId,
    LONG* geometryType)
{
    if (geometryType == nullptr)
    {
        return SetControlComErrorInfo(
            "The layer geometry type output pointer is null.",
            IID_IMapWinGISControl7,
            E_POINTER);
    }
    *geometryType = static_cast<LONG>(mwg::ShapeType::NullShape);
    if (layerId <= 0)
    {
        return SetControlComErrorInfo(
            "Layer ID must be positive.",
            IID_IMapWinGISControl7,
            E_INVALIDARG);
    }
    const mwg::MapLayer* layer =
        _view.GetMap().FindLayer(mwg::LayerId{static_cast<std::uint64_t>(layerId)});
    if (layer == nullptr)
    {
        return SetControlComErrorInfo(
            "Layer ID was not found.",
            IID_IMapWinGISControl7,
            E_INVALIDARG);
    }
    *geometryType = static_cast<LONG>(layer->Source().Type());
    return S_OK;
}

STDMETHODIMP CMapWinGISControl::GetLayerFeatureCount(
    const LONGLONG layerId,
    LONGLONG* count)
{
    if (count == nullptr)
    {
        return SetControlComErrorInfo(
            "The layer feature count output pointer is null.",
            IID_IMapWinGISControl7,
            E_POINTER);
    }
    *count = 0;
    if (layerId <= 0)
    {
        return SetControlComErrorInfo(
            "Layer ID must be positive.",
            IID_IMapWinGISControl7,
            E_INVALIDARG);
    }
    const mwg::MapLayer* layer =
        _view.GetMap().FindLayer(mwg::LayerId{static_cast<std::uint64_t>(layerId)});
    if (layer == nullptr)
    {
        return SetControlComErrorInfo(
            "Layer ID was not found.",
            IID_IMapWinGISControl7,
            E_INVALIDARG);
    }
    try
    {
        *count = static_cast<LONGLONG>(layer->Source().FeatureCount());
        return S_OK;
    }
    catch (const std::exception& exception)
    {
        return SetControlComErrorInfo(
            exception.what(),
            IID_IMapWinGISControl7,
            E_FAIL);
    }
}

STDMETHODIMP CMapWinGISControl::GetLayerSourcePath(
    const LONGLONG layerId,
    BSTR* path)
{
    if (path == nullptr)
    {
        return SetControlComErrorInfo(
            "The layer source path output pointer is null.",
            IID_IMapWinGISControl7,
            E_POINTER);
    }
    *path = nullptr;
    if (layerId <= 0)
    {
        return SetControlComErrorInfo(
            "Layer ID must be positive.",
            IID_IMapWinGISControl7,
            E_INVALIDARG);
    }
    const mwg::MapLayer* layer =
        _view.GetMap().FindLayer(mwg::LayerId{static_cast<std::uint64_t>(layerId)});
    if (layer == nullptr)
    {
        return SetControlComErrorInfo(
            "Layer ID was not found.",
            IID_IMapWinGISControl7,
            E_INVALIDARG);
    }
    try
    {
        const HRESULT result =
            CopyToBstr(layer->Dataset().Path().native(), path);
        return FAILED(result)
            ? SetControlComErrorInfo(
                "The layer source path could not be converted to a BSTR.",
                IID_IMapWinGISControl7,
                result)
            : S_OK;
    }
    catch (const std::exception& exception)
    {
        return SetControlComErrorInfo(
            exception.what(),
            IID_IMapWinGISControl7,
            E_FAIL);
    }
}

STDMETHODIMP CMapWinGISControl::GetLayerKind(
    const LONGLONG layerId,
    LayerKind* kind)
{
    if (kind == nullptr)
    {
        return SetControlComErrorInfo(
            "The layer kind output pointer is null.",
            IID_IMapWinGISControl7,
            E_POINTER);
    }

    *kind = LayerKindVector;
    if (layerId <= 0)
    {
        return SetControlComErrorInfo(
            "Layer ID must be positive.",
            IID_IMapWinGISControl7,
            E_INVALIDARG);
    }
    if (_view.GetMap().FindLayer(
            mwg::LayerId{static_cast<std::uint64_t>(layerId)}) == nullptr)
    {
        return SetControlComErrorInfo(
            "Layer ID was not found.",
            IID_IMapWinGISControl7,
            E_INVALIDARG);
    }
    return S_OK;
}

STDMETHODIMP CMapWinGISControl::GetLayerDrawingOptions(
    const LONGLONG layerId,
    OLE_COLOR* const fillColor,
    LONG* const fillTransparency,
    VARIANT_BOOL* const fillVisible,
    OLE_COLOR* const outlineColor,
    LONG* const outlineTransparency,
    LONG* const outlineWidth,
    VARIANT_BOOL* const outlineVisible,
    LONG* const lineWidth,
    VARIANT_BOOL* const lineVisible,
    LONG* const pointDiameter,
    LONG* const pointOutlineWidth,
    VARIANT_BOOL* const pointVisible)
{
    if (fillColor == nullptr ||
        fillTransparency == nullptr ||
        fillVisible == nullptr ||
        outlineColor == nullptr ||
        outlineTransparency == nullptr ||
        outlineWidth == nullptr ||
        outlineVisible == nullptr ||
        lineWidth == nullptr ||
        lineVisible == nullptr ||
        pointDiameter == nullptr ||
        pointOutlineWidth == nullptr ||
        pointVisible == nullptr)
    {
        return SetControlComErrorInfo(
            "A layer drawing-options output pointer is null.",
            IID_IMapWinGISControlLayerStyle,
            E_POINTER);
    }

    mwg::LayerId id;
    HRESULT result = ToLayerId(layerId, id);
    if (FAILED(result))
    {
        return SetControlComErrorInfo(
            "Layer ID must be positive.",
            IID_IMapWinGISControlLayerStyle,
            result);
    }
    const mwg::MapLayer* layer = _view.GetMap().FindLayer(id);
    if (layer == nullptr)
    {
        return SetControlComErrorInfo(
            "The layer ID is unknown.",
            IID_IMapWinGISControlLayerStyle,
            E_INVALIDARG);
    }

    const mwg::LayerDrawingOptions& options = layer->DrawingOptions();
    *fillColor = RGB(
        options.fillColor.red,
        options.fillColor.green,
        options.fillColor.blue);
    *fillTransparency = static_cast<LONG>(options.fillTransparency);
    *fillVisible = options.fillVisible ? VARIANT_TRUE : VARIANT_FALSE;
    *outlineColor = RGB(
        options.outlineColor.red,
        options.outlineColor.green,
        options.outlineColor.blue);
    *outlineTransparency = static_cast<LONG>(options.outlineTransparency);
    *outlineWidth = static_cast<LONG>(options.outlineWidth);
    *outlineVisible = options.outlineVisible ? VARIANT_TRUE : VARIANT_FALSE;
    *lineWidth = static_cast<LONG>(options.lineWidth);
    *lineVisible = options.lineVisible ? VARIANT_TRUE : VARIANT_FALSE;
    *pointDiameter = static_cast<LONG>(options.pointDiameter);
    *pointOutlineWidth = static_cast<LONG>(options.pointOutlineWidth);
    *pointVisible = options.pointVisible ? VARIANT_TRUE : VARIANT_FALSE;
    return S_OK;
}

STDMETHODIMP CMapWinGISControl::SetLayerDrawingOptions(
    const LONGLONG layerId,
    const OLE_COLOR fillColor,
    const LONG fillTransparency,
    const VARIANT_BOOL fillVisible,
    const OLE_COLOR outlineColor,
    const LONG outlineTransparency,
    const LONG outlineWidth,
    const VARIANT_BOOL outlineVisible,
    const LONG lineWidth,
    const VARIANT_BOOL lineVisible,
    const LONG pointDiameter,
    const LONG pointOutlineWidth,
    const VARIANT_BOOL pointVisible)
{
    ATL::CComPtr<CMapWinGISControl> lifetime(this);
    if (layerId <= 0)
    {
        return SetControlComErrorInfo(
            "Layer ID must be positive.",
            IID_IMapWinGISControlLayerStyle2,
            E_INVALIDARG);
    }
    if (fillTransparency < 0 || fillTransparency > 255 ||
        outlineTransparency < 0 || outlineTransparency > 255)
    {
        return SetControlComErrorInfo(
            "Layer drawing-option transparency must be between 0 and 255.",
            IID_IMapWinGISControlLayerStyle2,
            E_INVALIDARG);
    }
    const auto validVariantBool = [](const VARIANT_BOOL value)
    {
        return value == VARIANT_TRUE || value == VARIANT_FALSE;
    };
    if (!validVariantBool(fillVisible) ||
        !validVariantBool(outlineVisible) ||
        !validVariantBool(lineVisible) ||
        !validVariantBool(pointVisible))
    {
        return SetControlComErrorInfo(
            "Layer drawing-option visibility values must be VARIANT_TRUE or VARIANT_FALSE.",
            IID_IMapWinGISControlLayerStyle2,
            E_INVALIDARG);
    }

    mwg::LayerId id;
    const HRESULT idResult = ToLayerId(layerId, id);
    if (FAILED(idResult) || _view.GetMap().FindLayer(id) == nullptr)
    {
        return SetControlComErrorInfo(
            "The layer ID is unknown.",
            IID_IMapWinGISControlLayerStyle2,
            E_INVALIDARG);
    }

    COLORREF translatedFillColor{};
    COLORREF translatedOutlineColor{};
    const HRESULT fillColorResult =
        ::OleTranslateColor(fillColor, nullptr, &translatedFillColor);
    if (FAILED(fillColorResult))
    {
        return SetControlComErrorInfo(
            "The fill color could not be translated.",
            IID_IMapWinGISControlLayerStyle2,
            fillColorResult);
    }
    const HRESULT outlineColorResult =
        ::OleTranslateColor(outlineColor, nullptr, &translatedOutlineColor);
    if (FAILED(outlineColorResult))
    {
        return SetControlComErrorInfo(
            "The outline color could not be translated.",
            IID_IMapWinGISControlLayerStyle2,
            outlineColorResult);
    }

    const mwg::LayerDrawingOptions options{
        .fillColor = {
            static_cast<std::uint8_t>(GetRValue(translatedFillColor)),
            static_cast<std::uint8_t>(GetGValue(translatedFillColor)),
            static_cast<std::uint8_t>(GetBValue(translatedFillColor))},
        .fillTransparency = static_cast<std::uint8_t>(fillTransparency),
        .fillVisible = fillVisible == VARIANT_TRUE,
        .outlineColor = {
            static_cast<std::uint8_t>(GetRValue(translatedOutlineColor)),
            static_cast<std::uint8_t>(GetGValue(translatedOutlineColor)),
            static_cast<std::uint8_t>(GetBValue(translatedOutlineColor))},
        .outlineTransparency = static_cast<std::uint8_t>(outlineTransparency),
        .outlineWidth = static_cast<int>(outlineWidth),
        .outlineVisible = outlineVisible == VARIANT_TRUE,
        .lineWidth = static_cast<int>(lineWidth),
        .lineVisible = lineVisible == VARIANT_TRUE,
        .pointDiameter = static_cast<int>(pointDiameter),
        .pointOutlineWidth = static_cast<int>(pointOutlineWidth),
        .pointVisible = pointVisible == VARIANT_TRUE};

    try
    {
        if (_view.SetLayerDrawingOptions(id, options))
        {
            InvalidateLayerCache();
            FireViewChange();
            FlushLayerChanges();
        }
        return S_OK;
    }
    catch (const mwg::InvalidArgument& error)
    {
        return SetControlComErrorInfo(
            error.what(),
            IID_IMapWinGISControlLayerStyle2,
            E_INVALIDARG);
    }
    catch (const std::exception& error)
    {
        return SetControlComErrorInfo(
            error.what(),
            IID_IMapWinGISControlLayerStyle2,
            E_FAIL);
    }
    catch (...)
    {
        return SetControlComErrorInfo(
            "An unexpected error occurred while changing layer drawing options.",
            IID_IMapWinGISControlLayerStyle2,
            E_UNEXPECTED);
    }
}

bool CMapWinGISControl::ResizeView(const LONG width, const LONG height) noexcept
{
    try
    {
        return _view.Resize(
            static_cast<int>(std::clamp<LONG>(width, 0, mwg::Viewport::kMaxDimension)),
            static_cast<int>(std::clamp<LONG>(height, 0, mwg::Viewport::kMaxDimension)));
    }
    catch (const std::exception& exception)
    {
        ::OutputDebugStringA(exception.what());
        InvalidateLayerCache();
        FireViewChange();
        return false;
    }
    catch (...)
    {
        ::OutputDebugStringW(L"MapWinGIS: resizing the map view failed.\n");
        InvalidateLayerCache();
        FireViewChange();
        return false;
    }
}

bool CMapWinGISControl::CaptureMouse() noexcept
{
    if (m_bWndLess)
    {
        return m_spInPlaceSite != nullptr &&
            m_spInPlaceSite->SetCapture(TRUE) == S_OK;
    }

    if (m_hWnd == nullptr)
    {
        return false;
    }

    ::SetCapture(m_hWnd);
    return ::GetCapture() == m_hWnd;
}

void CMapWinGISControl::ReleaseMouseCapture() noexcept
{
    if (m_bWndLess)
    {
        if (m_spInPlaceSite != nullptr)
        {
            m_spInPlaceSite->SetCapture(FALSE);
        }
    }
    else if (m_hWnd != nullptr && ::GetCapture() == m_hWnd)
    {
        ::ReleaseCapture();
    }
}

void CMapWinGISControl::CancelInteraction() noexcept
{
    const bool captured = _interaction.State() != mwg::activex::GestureState::Idle;
    _interaction.Cancel();
    const bool zooming = _isMouseZooming;
    const bool panning = _isPanning;
    if (panning)
    {
        EndMousePan();
    }
    if (zooming)
    {
        CancelMouseZoom();
        FireViewChange();
    }
    if (captured && !panning && !zooming)
    {
        ReleaseMouseCapture();
    }
    UpdateInteractionCursor();
}

void CMapWinGISControl::SetSpaceOverride(const bool down) noexcept
{
    if (_interaction.SpaceDown() == down)
    {
        return;
    }
    CancelInteraction();
    (void)_interaction.SetSpaceDown(down);
    UpdateInteractionCursor();
}

void CMapWinGISControl::UpdateInteractionCursor() noexcept
{
    POINT screen{};
    if (!::GetCursorPos(&screen))
    {
        return;
    }
    HWND window = m_hWnd;
    if (m_bWndLess && m_spInPlaceSite != nullptr)
    {
        (void)m_spInPlaceSite->GetWindow(&window);
    }
    if (window == nullptr || ::WindowFromPoint(screen) != window || !::ScreenToClient(window, &screen))
    {
        return;
    }
    RECT bounds{};
    if (m_bWndLess)
    {
        bounds = m_rcPos;
    }
    else if (!::GetClientRect(window, &bounds))
    {
        return;
    }
    if (::PtInRect(&bounds, screen))
    {
        BOOL handled = FALSE;
        (void)OnSetCursor(WM_SETCURSOR, 0, 0, handled);
    }
}

LRESULT CMapWinGISControl::OnKeyDown(
    UINT,
    const WPARAM key,
    const LPARAM keyData,
    BOOL& handled)
{
    if (key == VK_TAB && _tileAttributionBoundsValid)
    {
        const bool reverse =
            (::GetKeyState(VK_SHIFT) & 0x8000) != 0;
        if (IsInternalTileAttributionTabTransition(
                _tileAttributionFocused,
                reverse,
                _tileAttributionReverseEntryPending))
        {
            _tileAttributionFocused =
                !reverse || _tileAttributionReverseEntryPending;
            _tileAttributionReverseEntryPending = false;
            FireViewChange();
            handled = TRUE;
        }
        else
        {
            _tileAttributionReverseEntryPending = false;
            handled = FALSE;
        }
        return 0;
    }
    if (_tileAttributionFocused &&
        _tileAttributionBoundsValid &&
        (key == VK_RETURN || key == VK_SPACE))
    {
        if ((keyData & 0x40000000L) != 0)
        {
            handled = TRUE;
            return 0;
        }
        (void)OpenTileAttribution();
        handled = TRUE;
        return 0;
    }
    if (key == VK_CONTROL)
    {
        UpdateInteractionCursor();
    }
    handled = key == VK_SPACE;
    if (handled)
    {
        SetSpaceOverride(true);
    }
    return 0;
}

LRESULT CMapWinGISControl::OnKeyUp(UINT, WPARAM key, LPARAM, BOOL& handled)
{
    if (key == VK_SPACE)
    {
        SetSpaceOverride(false);
        handled = TRUE;
        return 0;
    }
    if (_tileAttributionFocused &&
        _tileAttributionBoundsValid &&
        key == VK_RETURN)
    {
        handled = TRUE;
        return 0;
    }
    if (key == VK_CONTROL)
    {
        UpdateInteractionCursor();
    }
    handled = key == VK_SPACE;
    if (handled)
    {
        SetSpaceOverride(false);
    }
    return 0;
}

LRESULT CMapWinGISControl::OnSetFocus(
    UINT,
    WPARAM,
    LPARAM,
    BOOL& handled)
{
    _tileAttributionReverseEntryPending =
        _tileAttributionBoundsValid &&
        (::GetKeyState(VK_SHIFT) & 0x8000) != 0;
    handled = FALSE;
    return 0;
}

LRESULT CMapWinGISControl::OnKillFocus(UINT, WPARAM, LPARAM, BOOL& handled)
{
    const bool attributionFocused = _tileAttributionFocused;
    _tileAttributionFocused = false;
    _tileAttributionReverseEntryPending = false;
    if (attributionFocused)
    {
        FireViewChange();
    }
    CancelInteraction();
    (void)_interaction.SetSpaceDown(false);
    UpdateInteractionCursor();
    handled = FALSE;
    return 0;
}

LRESULT CMapWinGISControl::OnGetDlgCode(
    UINT,
    const WPARAM key,
    const LPARAM triggeringMessageAddress,
    BOOL& handled)
{
    handled = TRUE;
    bool spaceKey = key == VK_SPACE;
    const bool reverse =
        (::GetKeyState(VK_SHIFT) & 0x8000) != 0;
    bool attributionKey =
        (key == VK_TAB &&
         IsInternalTileAttributionTabTransition(
             _tileAttributionFocused,
             reverse,
             _tileAttributionReverseEntryPending)) ||
        (_tileAttributionFocused &&
         (key == VK_RETURN || key == VK_SPACE));
    if (triggeringMessageAddress != 0)
    {
        const auto* const triggeringMessage =
            reinterpret_cast<const MSG*>(triggeringMessageAddress);
        switch (triggeringMessage->message)
        {
            case WM_KEYDOWN:
            case WM_KEYUP:
            case WM_SYSKEYDOWN:
            case WM_SYSKEYUP:
                spaceKey = triggeringMessage->wParam == VK_SPACE;
                attributionKey =
                    (triggeringMessage->wParam == VK_TAB &&
                     IsInternalTileAttributionTabTransition(
                         _tileAttributionFocused,
                         reverse,
                         _tileAttributionReverseEntryPending)) ||
                    (_tileAttributionFocused &&
                     (triggeringMessage->wParam == VK_RETURN ||
                      triggeringMessage->wParam == VK_SPACE));
                break;
            default:
                spaceKey = false;
                attributionKey = false;
                break;
        }
    }
    if (!_tileAttributionBoundsValid)
    {
        attributionKey = false;
    }
    return attributionKey ? DLGC_WANTMESSAGE :
        spaceKey ? DLGC_WANTMESSAGE : 0;
}

LRESULT CMapWinGISControl::OnGetObject(
    UINT,
    const WPARAM reference,
    const LPARAM objectId,
    BOOL& handled)
{
    if (static_cast<DWORD>(objectId) !=
        static_cast<DWORD>(OBJID_CLIENT))
    {
        handled = FALSE;
        return 0;
    }
    handled = TRUE;
    return ::LresultFromObject(
        IID_IAccessible,
        reference,
        static_cast<IAccessible*>(this));
}

LRESULT CMapWinGISControl::OnSetCursor(UINT, WPARAM, LPARAM lParam, BOOL& handled)
{
    if (lParam != 0 && LOWORD(lParam) != HTCLIENT)
    {
        handled = FALSE;
        return 0;
    }
    HCURSOR cursor = mwg::activex::InteractionCursors::Pan();
    const auto cursorMode = _interaction.CursorMode(
        (::GetKeyState(VK_CONTROL) & 0x8000) != 0);
    switch (cursorMode)
    {
        case mwg::activex::MouseMode::ZoomIn: cursor = mwg::activex::InteractionCursors::ZoomIn(); break;
        case mwg::activex::MouseMode::ZoomOut: cursor = mwg::activex::InteractionCursors::ZoomOut(); break;
        default:
            if (_isPanning) cursor = mwg::activex::InteractionCursors::PanDragging();
            break;
    }
    if (cursor != nullptr)
    {
        ::SetCursor(cursor);
    }
    handled = TRUE;
    return TRUE;
}

void CMapWinGISControl::CancelMousePan() noexcept
{
    if (_isPanning)
    {
        _isPanning = false;
        // Drop the cache even when the control is closing or being destroyed:
        // a reactivated control must never present a frame from a drag that
        // ended without a final render.
        InvalidateLayerCache();
        ReleaseMouseCapture();
    }
}

void CMapWinGISControl::EndMousePan() noexcept
{
    if (!_isPanning)
    {
        return;
    }

    CancelMousePan();
    // The drag ended: rasterize the layers once at the final view so the
    // cached frame matches the new center exactly (a clamped pan can leave
    // the blitted frame up to half a pixel off). Every drag termination
    // path (button-up, capture loss, cancel mode, button released) goes
    // through here, so a terminated drag never leaves the shifted cached
    // frame on screen.
    InvalidateLayerCache();
    FireViewChange();
}

POINT CMapWinGISControl::ClampMousePointToViewport(POINT point) const noexcept
{
    const mwg::Viewport& viewport = _view.GetViewport();
    if (!viewport.IsValid())
    {
        return point;
    }

    // Pixel coordinates end at width - 1 and height - 1, but drag endpoints
    // may lie on the exclusive far edge so a selection can reach the boundary.
    point.x = std::clamp<LONG>(point.x, 0, viewport.Width());
    point.y = std::clamp<LONG>(point.y, 0, viewport.Height());
    return point;
}

void CMapWinGISControl::DrawMouseZoomRectangle(
    const HDC dc,
    const RECT& bounds) const noexcept
{
    if (!_isMouseZooming || dc == nullptr)
    {
        return;
    }

    const RECT selection{
        bounds.left + std::min(_mouseZoomStart.x, _mouseZoomEnd.x),
        bounds.top + std::min(_mouseZoomStart.y, _mouseZoomEnd.y),
        bounds.left + std::max(_mouseZoomStart.x, _mouseZoomEnd.x),
        bounds.top + std::max(_mouseZoomStart.y, _mouseZoomEnd.y)};
    const LONG selectionWidth = selection.right - selection.left;
    const LONG selectionHeight = selection.bottom - selection.top;
    if (selectionWidth <= 0 || selectionHeight <= 0)
    {
        return;
    }

    constexpr COLORREF kBorderColor = RGB(0, 120, 215);
    constexpr COLORREF kFillColor = RGB(173, 216, 230);
    constexpr BYTE kBorderOpacity = 230;
    constexpr BYTE kFillOpacity = 38;
    constexpr LONG kBorderWidth = 2;

    const HDC blendDc = ::CreateCompatibleDC(dc);
    if (blendDc == nullptr)
    {
        ::DrawFocusRect(dc, &selection);
        return;
    }

    const HBITMAP blendBitmap = ::CreateCompatibleBitmap(dc, 1, 1);
    if (blendBitmap == nullptr)
    {
        ::DeleteDC(blendDc);
        ::DrawFocusRect(dc, &selection);
        return;
    }

    const HGDIOBJ originalBitmap = ::SelectObject(blendDc, blendBitmap);
    if (originalBitmap == nullptr || originalBitmap == HGDI_ERROR)
    {
        ::DeleteObject(blendBitmap);
        ::DeleteDC(blendDc);
        ::DrawFocusRect(dc, &selection);
        return;
    }

    const auto alphaBlendRect = [dc, blendDc](
        const RECT& rectangle,
        const COLORREF color,
        const BYTE opacity) noexcept
    {
        if (rectangle.right <= rectangle.left || rectangle.bottom <= rectangle.top)
        {
            return true;
        }

        if (::SetPixelV(blendDc, 0, 0, color) == FALSE)
        {
            return false;
        }

        const BLENDFUNCTION blendFunction{AC_SRC_OVER, 0, opacity, 0};
        return ::AlphaBlend(
            dc,
            rectangle.left,
            rectangle.top,
            rectangle.right - rectangle.left,
            rectangle.bottom - rectangle.top,
            blendDc,
            0,
            0,
            1,
            1,
            blendFunction) != FALSE;
    };

    const LONG topBorderHeight = std::min(kBorderWidth, selectionHeight);
    const LONG bottomBorderHeight = std::min(
        kBorderWidth,
        selectionHeight - topBorderHeight);
    const LONG leftBorderWidth = std::min(kBorderWidth, selectionWidth);
    const LONG rightBorderWidth = std::min(
        kBorderWidth,
        selectionWidth - leftBorderWidth);
    const LONG middleTop = selection.top + topBorderHeight;
    const LONG middleBottom = selection.bottom - bottomBorderHeight;

    const RECT fill{
        selection.left + leftBorderWidth,
        middleTop,
        selection.right - rightBorderWidth,
        middleBottom};
    const RECT topBorder{
        selection.left,
        selection.top,
        selection.right,
        middleTop};
    const RECT bottomBorder{
        selection.left,
        middleBottom,
        selection.right,
        selection.bottom};
    const RECT leftBorder{
        selection.left,
        middleTop,
        selection.left + leftBorderWidth,
        middleBottom};
    const RECT rightBorder{
        selection.right - rightBorderWidth,
        middleTop,
        selection.right,
        middleBottom};

    bool blended = alphaBlendRect(fill, kFillColor, kFillOpacity);
    blended = blended && alphaBlendRect(topBorder, kBorderColor, kBorderOpacity);
    blended = blended && alphaBlendRect(bottomBorder, kBorderColor, kBorderOpacity);
    blended = blended && alphaBlendRect(leftBorder, kBorderColor, kBorderOpacity);
    blended = blended && alphaBlendRect(rightBorder, kBorderColor, kBorderOpacity);

    ::SelectObject(blendDc, originalBitmap);
    ::DeleteObject(blendBitmap);
    ::DeleteDC(blendDc);

    if (!blended)
    {
        ::DrawFocusRect(dc, &selection);
    }
}

void CMapWinGISControl::CancelMouseZoom() noexcept
{
    if (!_isMouseZooming)
    {
        return;
    }

    _isMouseZooming = false;
    _mouseZoomStart = {};
    _mouseZoomEnd = {};
    ReleaseMouseCapture();
}

void CMapWinGISControl::EndMouseZoom(const bool applyZoom) noexcept
{
    if (!_isMouseZooming)
    {
        return;
    }

    const POINT start = _mouseZoomStart;
    const POINT end = _mouseZoomEnd;
    CancelMouseZoom();

    constexpr LONG kMinimumRectangleSize = 4;
    const LONG left = std::min(start.x, end.x);
    const LONG top = std::min(start.y, end.y);
    const LONG right = std::max(start.x, end.x);
    const LONG bottom = std::max(start.y, end.y);
    const LONG selectionWidth = right - left;
    const LONG selectionHeight = bottom - top;
    const mwg::Viewport& viewport = _view.GetViewport();
    if (applyZoom && viewport.IsValid() &&
        selectionWidth >= kMinimumRectangleSize &&
        selectionHeight >= kMinimumRectangleSize)
    {
        const double factor = std::min(
            static_cast<double>(viewport.Width()) / selectionWidth,
            static_cast<double>(viewport.Height()) / selectionHeight);
        if (factor > 1.0)
        {
            const mwg::ScreenPoint center{
                (static_cast<double>(left) + right) / 2.0,
                (static_cast<double>(top) + bottom) / 2.0};
            const std::optional<mwg::MapPoint> selectionCenter =
                viewport.ScreenToMap(center);
            if (selectionCenter.has_value())
            {
                bool changed = false;
                const HRESULT result = RunViewOperation(
                    [this, center, factor, selectionCenter]()
                    {
                        return ZoomAtAndCenter(
                            _view, center, factor, selectionCenter);
                    },
                    changed);
                if (SUCCEEDED(result) && changed)
                {
                    InvalidateLayerCache();
                }
            }
        }
    }

    FireViewChange();
}

bool CMapWinGISControl::OpenTileAttribution() noexcept
{
#if defined(MWG_ACTIVEX_TEST_HOOKS)
    if (g_tileAttributionOpenFailure.load(std::memory_order_acquire))
    {
        ::OutputDebugStringW(
            L"MapWinGIS: simulated background tile attribution open failure.\n");
        return false;
    }
#endif
    try
    {
        const CA2W url(
            _view.GetTileProvider().AttributionUrl().data(),
            CP_UTF8);
        if (url.m_psz != nullptr &&
            reinterpret_cast<INT_PTR>(
                ::ShellExecuteW(
                    nullptr,
                    L"open",
                    url,
                    nullptr,
                    nullptr,
                    SW_SHOWNORMAL)) > 32)
        {
            return true;
        }
    }
    catch (const std::exception& exception)
    {
        ::OutputDebugStringA(exception.what());
    }
    catch (...)
    {
    }
    ::OutputDebugStringW(
        L"MapWinGIS: unable to open the background tile attribution URL.\n");
    return false;
}

void CMapWinGISControl::DrawTileAttribution(
    const HDC dc,
    const RECT& bounds,
    const bool interactive) noexcept
{
    if (interactive)
    {
        _tileAttributionBoundsValid = false;
    }
    if (dc == nullptr ||
        !_view.IsTileLayerEnabled() ||
        !_view.GetMap().Projection().has_value() ||
        bounds.right <= bounds.left ||
        bounds.bottom <= bounds.top)
    {
        if (interactive)
        {
            _tileAttributionFocused = false;
        }
        return;
    }

    try
    {
        const CA2W attribution(
            _view.GetTileProvider().Attribution().data(),
            CP_UTF8);
        if (attribution.m_psz == nullptr)
        {
            return;
        }

        constexpr LONG kMargin = 3;
        const LONG availableWidth =
            bounds.right - bounds.left - 2 * kMargin;
        if (availableWidth <= 0)
        {
            return;
        }
        RECT textBounds{};
        const HFONT baseFont =
            static_cast<HFONT>(::GetStockObject(DEFAULT_GUI_FONT));
        LOGFONTW fontDescription{};
        HFONT font = baseFont;
        if (baseFont != nullptr &&
            ::GetObjectW(
                baseFont,
                sizeof(fontDescription),
                &fontDescription) != 0)
        {
            fontDescription.lfUnderline = TRUE;
            font = ::CreateFontIndirectW(&fontDescription);
            if (font == nullptr)
            {
                font = baseFont;
            }
        }
        const HGDIOBJ previousFont = ::SelectObject(dc, font);
        if (::DrawTextW(
                dc,
                attribution,
                -1,
                &textBounds,
                DT_CALCRECT | DT_NOPREFIX | DT_SINGLELINE) == 0)
        {
            if (previousFont != nullptr && previousFont != HGDI_ERROR)
            {
                (void)::SelectObject(dc, previousFont);
            }
            if (font != baseFont)
            {
                (void)::DeleteObject(font);
            }
            return;
        }
        LONG width = textBounds.right - textBounds.left;
        LONG height = textBounds.bottom - textBounds.top;
        bool wrapped = false;
        if (width > availableWidth)
        {
            textBounds = RECT{0, 0, availableWidth, 0};
            if (::DrawTextW(
                    dc,
                    attribution,
                    -1,
                    &textBounds,
                    DT_CALCRECT | DT_NOPREFIX | DT_WORDBREAK) == 0)
            {
                if (previousFont != nullptr && previousFont != HGDI_ERROR)
                {
                    (void)::SelectObject(dc, previousFont);
                }
                if (font != baseFont)
                {
                    (void)::DeleteObject(font);
                }
                return;
            }
            width = textBounds.right - textBounds.left;
            height = textBounds.bottom - textBounds.top;
            wrapped = true;
        }
        RECT badge{
            bounds.right - width - 2 * kMargin,
            bounds.bottom - height - 2 * kMargin,
            bounds.right,
            bounds.bottom};
        if (badge.left < bounds.left)
        {
            badge.left = bounds.left;
        }
        if (badge.top < bounds.top)
        {
            badge.top = bounds.top;
        }
        const HBRUSH background = ::CreateSolidBrush(RGB(255, 255, 255));
        if (background != nullptr)
        {
            (void)::FillRect(dc, &badge, background);
            (void)::DeleteObject(background);
        }
        const int previousBackgroundMode = ::SetBkMode(dc, TRANSPARENT);
        const COLORREF previousTextColor =
            ::SetTextColor(dc, RGB(0, 70, 170));
        const LONG textLeft = badge.left + kMargin;
        const LONG textTop = badge.top + kMargin;
        RECT text{
            textLeft,
            textTop,
            badge.right - kMargin,
            badge.bottom - kMargin};
        (void)::DrawTextW(
            dc,
            attribution,
            -1,
            &text,
            wrapped
                ? DT_NOPREFIX | DT_WORDBREAK
                : DT_NOPREFIX | DT_SINGLELINE | DT_VCENTER);
        if (interactive && _tileAttributionFocused)
        {
            RECT focusBounds = badge;
            ::InflateRect(&focusBounds, -1, -1);
            (void)::DrawFocusRect(dc, &focusBounds);
        }
        (void)::SetTextColor(dc, previousTextColor);
        (void)::SetBkMode(dc, previousBackgroundMode);
        if (previousFont != nullptr && previousFont != HGDI_ERROR)
        {
            (void)::SelectObject(dc, previousFont);
        }
        if (font != baseFont)
        {
            (void)::DeleteObject(font);
        }

        if (interactive)
        {
            _tileAttributionBounds = badge;
            ::OffsetRect(
                &_tileAttributionBounds,
                -bounds.left,
                -bounds.top);
            _tileAttributionBoundsValid = true;
        }
    }
    catch (const std::exception& exception)
    {
        ::OutputDebugStringA(exception.what());
    }
    catch (...)
    {
        ::OutputDebugStringW(
            L"MapWinGIS: unable to draw background tile attribution.\n");
    }
}

bool CMapWinGISControl::GetMousePoint(
    const LPARAM lParam,
    const bool screenCoordinates,
    POINT& point) const noexcept
{
    point = POINT{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};

    HWND coordinateWindow = m_hWnd;
    if (screenCoordinates)
    {
        if (m_bWndLess)
        {
            if (m_spInPlaceSite == nullptr ||
                FAILED(m_spInPlaceSite->GetWindow(&coordinateWindow)))
            {
                return false;
            }
        }

        if (coordinateWindow == nullptr ||
            !::ScreenToClient(coordinateWindow, &point))
        {
            return false;
        }
    }

    if (m_bWndLess)
    {
        point.x -= m_rcPos.left;
        point.y -= m_rcPos.top;
    }
    return true;
}

LRESULT CMapWinGISControl::OnLButtonDown(
    UINT,
    const WPARAM wParam,
    const LPARAM lParam,
    BOOL& handled)
{
    if (_interaction.State() != mwg::activex::GestureState::Idle)
    {
        handled = TRUE;
        return 0;
    }
    POINT point{};
    if (!GetMousePoint(lParam, false, point))
    {
        handled = FALSE;
        return 0;
    }

    if (_tileAttributionBoundsValid &&
        ::PtInRect(&_tileAttributionBounds, point) != FALSE)
    {
        (void)OpenTileAttribution();
        handled = TRUE;
        return 0;
    }

    const mwg::Viewport& viewport = _view.GetViewport();
    if (!viewport.IsValid() || point.x < 0 || point.x >= viewport.Width() ||
        point.y < 0 || point.y >= viewport.Height() || !CaptureMouse())
    {
        handled = FALSE;
        return 0;
    }

    if (m_bWndLess && m_spInPlaceSite != nullptr)
    {
        (void)m_spInPlaceSite->SetFocus(TRUE);
    }
    else if (m_hWnd != nullptr)
    {
        (void)::SetFocus(m_hWnd);
    }
    _interaction.MouseDown(point.x, point.y, (wParam & MK_CONTROL) != 0, (wParam & MK_SHIFT) != 0);
    _lastPanPoint = point;
    _mouseZoomStart = ClampMousePointToViewport(point);
    _mouseZoomEnd = _mouseZoomStart;
    handled = TRUE;
    return 0;
}

LRESULT CMapWinGISControl::OnMouseMove(
    UINT,
    const WPARAM wParam,
    const LPARAM lParam,
    BOOL& handled)
{
    if (_interaction.State() != mwg::activex::GestureState::Idle)
    {
        if ((wParam & MK_LBUTTON) == 0)
        {
            CancelInteraction();
            handled = TRUE;
            return 0;
        }
        POINT point{};
        if (!GetMousePoint(lParam, false, point))
        {
            handled = TRUE;
            return 0;
        }
        _interaction.MouseMove(point.x, point.y);
        if (_interaction.State() == mwg::activex::GestureState::Dragging)
        {
            if (_interaction.Kind() == mwg::activex::GestureKind::Pan && !_isPanning)
            {
                _isPanning = true;
                UpdateInteractionCursor();
            }
            else if (_interaction.Kind() == mwg::activex::GestureKind::Rectangle && !_isMouseZooming)
            {
                _isMouseZooming = true;
            }
        }
        if (!_isPanning && !_isMouseZooming)
        {
            handled = TRUE;
            return 0;
        }
    }
    if (_isMouseZooming)
    {
        if ((wParam & MK_LBUTTON) == 0)
        {
            CancelMouseZoom();
            FireViewChange();
            handled = TRUE;
            return 0;
        }

        POINT point{};
        if (GetMousePoint(lParam, false, point))
        {
            point = ClampMousePointToViewport(point);
            if (point.x != _mouseZoomEnd.x || point.y != _mouseZoomEnd.y)
            {
                _mouseZoomEnd = point;
                FireViewChange();
            }
        }
        handled = TRUE;
        return 0;
    }

    if (!_isPanning)
    {
        handled = FALSE;
        return 0;
    }

    if ((wParam & MK_LBUTTON) == 0)
    {
        EndMousePan();
        handled = TRUE;
        return 0;
    }

    POINT point{};
    if (!GetMousePoint(lParam, false, point))
    {
        handled = TRUE;
        return 0;
    }

    const LONG pixelDeltaX = point.x - _lastPanPoint.x;
    const LONG pixelDeltaY = point.y - _lastPanPoint.y;
    _lastPanPoint = point;
    if (pixelDeltaX == 0 && pixelDeltaY == 0)
    {
        handled = TRUE;
        return 0;
    }

    const std::optional<double> resolution = _view.GetViewport().Resolution();
    if (!resolution.has_value())
    {
        handled = TRUE;
        return 0;
    }

    // The drag pan changes only the view center, so OnDraw can serve the
    // frame from the layer cache; the cache is dropped on button-up.
    bool changed = false;
    const HRESULT result = RunViewOperation(
        [this, pixelDeltaX, pixelDeltaY, resolution]()
        {
            return _view.Pan(
                -static_cast<double>(pixelDeltaX) * *resolution,
                static_cast<double>(pixelDeltaY) * *resolution);
        },
        changed);
    if (SUCCEEDED(result) && changed)
    {
        FireViewChange();
    }

    handled = TRUE;
    return 0;
}

LRESULT CMapWinGISControl::OnLButtonUp(
    UINT,
    WPARAM,
    const LPARAM lParam,
    BOOL& handled)
{
    if (_interaction.State() != mwg::activex::GestureState::Idle)
    {
        POINT point{};
        if (!GetMousePoint(lParam, false, point))
        {
            CancelInteraction();
            handled = TRUE;
            return 0;
        }
        BOOL moveHandled = FALSE;
        (void)OnMouseMove(WM_MOUSEMOVE, MK_LBUTTON, lParam, moveHandled);
        const auto action = _interaction.MouseUp(point.x, point.y);
        if (_isMouseZooming)
        {
            EndMouseZoom(action == mwg::activex::GestureKind::Rectangle);
        }
        else if (_isPanning)
        {
            EndMousePan();
        }
        else
        {
            ReleaseMouseCapture();
            if (action == mwg::activex::GestureKind::ZoomIn ||
                action == mwg::activex::GestureKind::ZoomOut)
            {
                const double factor = action == mwg::activex::GestureKind::ZoomIn
                    ? mwg::MapView::kDefaultZoomFactor : 1.0 / mwg::MapView::kDefaultZoomFactor;
                const mwg::ScreenPoint screenPoint{
                    static_cast<double>(point.x),
                    static_cast<double>(point.y)};
                const std::optional<mwg::MapPoint> clickedMapPoint =
                    action == mwg::activex::GestureKind::ZoomIn
                        ? _view.GetViewport().ScreenToMap(screenPoint)
                        : std::nullopt;
                bool changed = false;
                const HRESULT result = RunViewOperation(
                    [this,
                     screenPoint,
                     factor,
                     clickedMapPoint]()
                    {
                        return ZoomAtAndCenter(
                            _view, screenPoint, factor, clickedMapPoint);
                    }, changed);
                if (SUCCEEDED(result) && changed)
                {
                    InvalidateLayerCache();
                    FireViewChange();
                }
            }
        }
        UpdateInteractionCursor();
        handled = TRUE;
        return 0;
    }
    if (_isMouseZooming)
    {
        POINT point{};
        if (GetMousePoint(lParam, false, point))
        {
            _mouseZoomEnd = ClampMousePointToViewport(point);
        }
        EndMouseZoom(true);
        handled = TRUE;
        return 0;
    }

    if (!_isPanning)
    {
        handled = FALSE;
        return 0;
    }

    EndMousePan();
    handled = TRUE;
    return 0;
}

LRESULT CMapWinGISControl::OnMouseWheel(
    UINT,
    const WPARAM wParam,
    const LPARAM lParam,
    BOOL& handled)
{
    if (_interaction.State() != mwg::activex::GestureState::Idle)
    {
        CancelInteraction();
    }
    if (_isMouseZooming)
    {
        CancelMouseZoom();
        FireViewChange();
    }

    const int wheelDelta = GET_WHEEL_DELTA_WPARAM(wParam);
    POINT point{};
    const mwg::Viewport& viewport = _view.GetViewport();
    if (wheelDelta == 0 ||
        !viewport.IsValid() ||
        !GetMousePoint(lParam, true, point) ||
        point.x < 0 || point.x >= viewport.Width() ||
        point.y < 0 || point.y >= viewport.Height())
    {
        handled = FALSE;
        return 0;
    }

    const double factor = std::pow(
        kMouseWheelZoomFactor,
        static_cast<double>(wheelDelta) / WHEEL_DELTA);
    bool changed = false;
    const HRESULT result = RunViewOperation(
        [this, point, factor]()
        {
            return _view.ZoomAt(
                {static_cast<double>(point.x), static_cast<double>(point.y)},
                factor);
        },
        changed);
    if (SUCCEEDED(result) && changed)
    {
        InvalidateLayerCache();
        FireViewChange();
    }

    handled = TRUE;
    return 0;
}

LRESULT CMapWinGISControl::OnCaptureChanged(
    UINT,
    WPARAM,
    LPARAM,
    BOOL& handled)
{
    _interaction.Cancel();
    EndMousePan();
    const bool mouseZoomCancelled = _isMouseZooming;
    CancelMouseZoom();
    if (mouseZoomCancelled)
    {
        FireViewChange();
    }
    UpdateInteractionCursor();
    handled = TRUE;
    return 0;
}

LRESULT CMapWinGISControl::OnCancelMode(
    UINT,
    WPARAM,
    LPARAM,
    BOOL& handled)
{
    CancelInteraction();
    handled = TRUE;
    return 0;
}

LRESULT CMapWinGISControl::OnCreate(UINT, WPARAM, LPARAM, BOOL& handled)
{
    const HRESULT result = _gdalEvents.Reactivate();
    if (FAILED(result))
    {
        ::OutputDebugStringW(L"MapWinGIS: unable to reactivate GDAL operations.\n");
    }
    _gdalEvents.OnSize();
    InvalidateLayerCache();
    PrepareFillMeshesInBackground();
    handled = FALSE;
    return 0;
}

LRESULT CMapWinGISControl::OnSize(
    UINT,
    WPARAM,
    const LPARAM lParam,
    BOOL& handled)
{
    if (_interaction.State() != mwg::activex::GestureState::Idle)
    {
        CancelInteraction();
    }
    _gdalEvents.OnSize();
    const bool mouseZoomCancelled = _isMouseZooming;
    CancelMouseZoom();
    if (ResizeView(LOWORD(lParam), HIWORD(lParam)))
    {
        InvalidateLayerCache();
        FireViewChange();
    }
    else if (mouseZoomCancelled)
    {
        FireViewChange();
    }
    handled = TRUE;
    return 0;
}

LRESULT CMapWinGISControl::OnGdalDispatch(
    UINT,
    WPARAM,
    LPARAM,
    BOOL& handled)
{
    return _gdalEvents.OnDispatch(handled);
}

LRESULT CMapWinGISControl::OnDestroy(
    UINT,
    WPARAM,
    LPARAM,
    BOOL& handled)
{
    const bool captured = _interaction.State() != mwg::activex::GestureState::Idle;
    _interaction.Cancel();
    (void)_interaction.SetSpaceDown(false);
    if (captured && !_isPanning && !_isMouseZooming)
    {
        ReleaseMouseCapture();
    }
    CancelMousePan();
    CancelMouseZoom();
    _view.CancelTileRequests();
    _renderer.InvalidateSceneCache();
    _renderer.ConfigureFillMeshPreparation(nullptr, nullptr);
    _view.SetTileUpdateCallback(nullptr, nullptr);
    if (_fillMeshPreparationDispatch != nullptr)
    {
        _fillMeshPreparationDispatch->Destroy();
        _fillMeshPreparationDispatch.reset();
    }
    if (_tileUpdateDispatch != nullptr)
    {
        _tileUpdateDispatch->Destroy();
        _tileUpdateDispatch.reset();
    }
    _gdalEvents.OnDestroy();
    handled = FALSE;
    return 0;
}

void CMapWinGISControl::DispatchGdalNotifications(void* const control) noexcept
{
    auto* const instance = static_cast<CMapWinGISControl*>(control);
    ATL::CComPtr<CMapWinGISControl> lifetime(instance);
    BOOL handled = FALSE;
    try
    {
        instance->OnGdalDispatch(
            mwg::activex::kGdalDispatchMessage,
            0,
            0,
            handled);
    }
    catch (const std::exception& exception)
    {
        ::OutputDebugStringA(exception.what());
    }
    catch (...)
    {
        // This callback is noexcept; a non-standard exception must not
        // terminate the host process.
        ::OutputDebugStringW(L"MapWinGIS: unexpected exception while dispatching GDAL notifications.\n");
    }
}

bool CMapWinGISControl::WakeFillMeshPreparation(
    void* const context) noexcept
{
    return ::PostMessageW(
        static_cast<HWND>(context),
        mwg::activex::kGdalDispatchMessage,
        0,
        0) != FALSE;
}

bool CMapWinGISControl::WakeTileUpdate(
    void* const context) noexcept
{
    return ::PostMessageW(
               static_cast<HWND>(context),
               mwg::activex::kGdalDispatchMessage,
               0,
               0) != FALSE;
}

void CMapWinGISControl::DispatchTileUpdate(
    void* const control) noexcept
{
    auto* const instance = static_cast<CMapWinGISControl*>(control);
    ATL::CComPtr<CMapWinGISControl> lifetime(instance);
    try
    {
        instance->InvalidateLayerCache();
        instance->FireViewChange();
    }
    catch (const std::exception& exception)
    {
        ::OutputDebugStringA(exception.what());
    }
    catch (...)
    {
        ::OutputDebugStringW(
            L"MapWinGIS: unexpected exception while publishing tile updates.\n");
    }
}

void CMapWinGISControl::DispatchFillMeshPreparation(
    void* const control) noexcept
{
    auto* const instance = static_cast<CMapWinGISControl*>(control);
    ATL::CComPtr<CMapWinGISControl> lifetime(instance);
    try
    {
        if (instance->_fillMeshPreparationDispatch != nullptr)
        {
            instance->_fillMeshPreparationDispatch->StopRetryTimer();
        }
        if (instance->_layerFramePending)
        {
            // Posted completions outrank WM_PAINT, so they can arrive before
            // the GDI frame of a new or changed scene is presented. Warming
            // the OpenGL target here would delay that frame; OnDraw re-posts
            // the wake once the frame has been presented.
            instance->_fillMeshPublicationDeferred = true;
            instance->FireViewChange();
            return;
        }
        if (instance->_renderer.PublishPreparedFillMeshes())
        {
            const mwg::Viewport& viewport = instance->_view.GetViewport();
            instance->_renderer.WarmUpOpenGl(
                instance->_view.Scene(), viewport.Width(), viewport.Height());
            instance->InvalidateLayerCache();
            instance->FireViewChange();
        }
        if (instance->_fillMeshPreparationDispatch != nullptr)
        {
            if (instance->_renderer.HasCompletedFillMeshPreparation())
            {
                if (!instance->_fillMeshPreparationDispatch->StartRetryTimer())
                {
                    ::OutputDebugStringW(
                        L"MapWinGIS: unable to arm the fill-mesh retry timer.\n");
                }
            }
            else
            {
                instance->_fillMeshPreparationDispatch->StopRetryTimer();
            }
        }
    }
    catch (const std::exception& exception)
    {
        ::OutputDebugStringA(exception.what());
    }
    catch (...)
    {
        ::OutputDebugStringW(
            L"MapWinGIS: unexpected exception while publishing fill meshes.\n");
    }
}

bool CMapWinGISControl::EnsureFillMeshPreparationDispatch() noexcept
{
    if (_fillMeshPreparationDispatch != nullptr)
    {
        return true;
    }
    try
    {
        auto dispatch = std::make_shared<mwg::activex::GdalDispatchWindow>();
        const HWND window = dispatch->Create(
            &CMapWinGISControl::DispatchFillMeshPreparation,
            this);
        if (window == nullptr)
        {
            ::OutputDebugStringW(
                L"MapWinGIS: unable to create the fill-mesh dispatch window.\n");
            return false;
        }
        _fillMeshPreparationDispatch = std::move(dispatch);
        _renderer.ConfigureFillMeshPreparation(
            &CMapWinGISControl::WakeFillMeshPreparation,
            static_cast<void*>(window));
        return true;
    }
    catch (const std::exception& exception)
    {
        ::OutputDebugStringA(exception.what());
        return false;
    }
    catch (...)
    {
        ::OutputDebugStringW(
            L"MapWinGIS: unable to initialize background fill-mesh preparation.\n");
        return false;
    }
}

bool CMapWinGISControl::EnsureTileUpdateDispatch() noexcept
{
    if (_tileUpdateDispatch != nullptr)
    {
        return true;
    }
    try
    {
        auto dispatch = std::make_shared<mwg::activex::GdalDispatchWindow>();
        const HWND window = dispatch->Create(
            &CMapWinGISControl::DispatchTileUpdate,
            this);
        if (window == nullptr)
        {
            ::OutputDebugStringW(
                L"MapWinGIS: unable to create the tile update dispatch window.\n");
            return false;
        }
        _tileUpdateDispatch = std::move(dispatch);
        _view.SetTileUpdateCallback(
            &CMapWinGISControl::WakeTileUpdate,
            static_cast<void*>(window));
        _view.EnableTileLayer();
        return true;
    }
    catch (const std::exception& exception)
    {
        ::OutputDebugStringA(exception.what());
        return false;
    }
    catch (...)
    {
        ::OutputDebugStringW(
            L"MapWinGIS: unable to initialize background tile updates.\n");
        return false;
    }
}

void CMapWinGISControl::PrepareFillMeshesInBackground() noexcept
{
    if (_renderer.GetPreference() ==
            mwg::activex::VectorRenderBackendPreference::Gdi ||
        !EnsureFillMeshPreparationDispatch())
    {
        return;
    }
    try
    {
        _renderer.PrepareFillMeshesInBackground(_view.Scene());
    }
    catch (const std::exception& exception)
    {
        ::OutputDebugStringA(exception.what());
    }
    catch (...)
    {
        ::OutputDebugStringW(
            L"MapWinGIS: unable to queue background fill-mesh preparation.\n");
    }
}

STDMETHODIMP CMapWinGISControl::Close(const DWORD saveOption)
{
    const bool captured = _interaction.State() != mwg::activex::GestureState::Idle;
    _interaction.Cancel();
    (void)_interaction.SetSpaceDown(false);
    if (captured && !_isPanning && !_isMouseZooming)
    {
        ReleaseMouseCapture();
    }
    CancelMousePan();
    CancelMouseZoom();
    _view.CancelTileRequests();
    _renderer.InvalidateSceneCache();
    _renderer.ConfigureFillMeshPreparation(nullptr, nullptr);
    _view.SetTileUpdateCallback(nullptr, nullptr);
    if (_fillMeshPreparationDispatch != nullptr)
    {
        _fillMeshPreparationDispatch->Destroy();
        _fillMeshPreparationDispatch.reset();
    }
    if (_tileUpdateDispatch != nullptr)
    {
        _tileUpdateDispatch->Destroy();
        _tileUpdateDispatch.reset();
    }
    _gdalEvents.Close();
    _vectorLoadOperations.clear();
    const HRESULT result = ATL::IOleObjectImpl<CMapWinGISControl>::Close(saveOption);
    return FAILED(result)
        ? SetControlComErrorInfo("The ActiveX control could not be closed.", IID_IMapWinGISControl4, result)
        : result;
}

STDMETHODIMP CMapWinGISControl::SetClientSite(IOleClientSite* const clientSite)
{
    const HRESULT result = ATL::IOleObjectImpl<CMapWinGISControl>::SetClientSite(clientSite);
    if (SUCCEEDED(result) && clientSite != nullptr)
    {
        const HRESULT reset = _gdalEvents.Reactivate();
        if (FAILED(reset))
            return SetControlComErrorInfo("The GDAL operation source could not be reactivated.", IID_IMapWinGISControlGdal, reset);
        InvalidateLayerCache();
        PrepareFillMeshesInBackground();
    }
    return FAILED(result)
        ? SetControlComErrorInfo("The ActiveX client site could not be changed.", IID_IMapWinGISControl4, result)
        : result;
}

STDMETHODIMP CMapWinGISControl::SetObjectRects(LPCRECT position, LPCRECT clip)
{
    if (position == nullptr || clip == nullptr)
    {
        return SetControlComErrorInfo("The object position or clip rectangle is null.", IID_IMapWinGISControl4, E_POINTER);
    }
    const HRESULT result =
        ATL::IOleInPlaceObjectWindowlessImpl<CMapWinGISControl>::SetObjectRects(position, clip);
    if (SUCCEEDED(result) && m_bWndLess)
    {
        if (_interaction.State() != mwg::activex::GestureState::Idle)
        {
            CancelInteraction();
        }
        const bool mouseZoomCancelled = _isMouseZooming;
        CancelMouseZoom();
        const LONGLONG width = static_cast<LONGLONG>(position->right) - position->left;
        const LONGLONG height = static_cast<LONGLONG>(position->bottom) - position->top;
        if (ResizeView(
                static_cast<LONG>(std::clamp<LONGLONG>(width, 0, mwg::Viewport::kMaxDimension)),
                static_cast<LONG>(std::clamp<LONGLONG>(height, 0, mwg::Viewport::kMaxDimension))))
        {
            InvalidateLayerCache();
            FireViewChange();
        }
        else if (mouseZoomCancelled)
        {
            FireViewChange();
        }
    }
    return FAILED(result)
        ? SetControlComErrorInfo("The ActiveX object rectangles could not be set.", IID_IMapWinGISControl4, result)
        : result;
}

void CMapWinGISControl::InvalidateLayerCache() noexcept
{
    _layerCacheValid = false;
    _layerFramePending = true;
}

void CMapWinGISControl::OnLayerFramePresented() noexcept
{
    _layerFramePending = false;
    if (!_fillMeshPublicationDeferred || _fillMeshPreparationDispatch == nullptr)
    {
        return;
    }
    _fillMeshPublicationDeferred = false;
    if (!_fillMeshPreparationDispatch->PostWake() &&
        !_fillMeshPreparationDispatch->StartRetryTimer())
    {
        ::OutputDebugStringW(
            L"MapWinGIS: unable to resume deferred fill-mesh publication.\n");
    }
}

bool CMapWinGISControl::TryBlitCachedLayers(
    HDC frameDc,
    const mwg::Viewport& viewport) noexcept
{
    if (!_layerCacheValid ||
        !_layerCache.IsValid() ||
        _layerCache.Width() != viewport.Width() ||
        _layerCache.Height() != viewport.Height())
    {
        return false;
    }

    const std::optional<double> resolution = viewport.Resolution();
    const std::optional<double> cacheResolution = _layerCacheViewport.Resolution();
    const std::optional<mwg::MapPoint> center = viewport.Center();
    const std::optional<mwg::MapPoint> cacheCenter = _layerCacheViewport.Center();
    if (!resolution.has_value() ||
        !cacheResolution.has_value() ||
        !center.has_value() ||
        !cacheCenter.has_value() ||
        *resolution != *cacheResolution)
    {
        // A resolution change (or a missing view) needs a re-render.
        return false;
    }

    // The cached background must match the color the frame is cleared with;
    // a system-color or high-contrast change would otherwise leave the old
    // background showing through an otherwise valid cache.
    if (::GetSysColor(COLOR_WINDOW) != _layerCacheBackground)
    {
        return false;
    }

    // GDI BitBlt addresses whole pixels only. The accumulated map-center
    // arithmetic can introduce tiny floating-point noise, but a genuine
    // fractional-pixel shift must use a fresh render rather than rounding.
    const double offsetX = (cacheCenter->x - center->x) / *resolution;
    const double offsetY = (center->y - cacheCenter->y) / *resolution;
    const LONG width = static_cast<LONG>(viewport.Width());
    const LONG height = static_cast<LONG>(viewport.Height());
    LONG shiftX = 0;
    LONG shiftY = 0;
    if (!mwg::activex::TryGetWholePixelPanShift(offsetX, width, shiftX) ||
        !mwg::activex::TryGetWholePixelPanShift(offsetY, height, shiftY))
    {
        return false;
    }

    // Destination (x, y) shows cache pixel (x - shiftX, y - shiftY); blit the
    // rectangle where that source position is inside the cached frame. The
    // rest of the destination keeps the background already painted.
    const LONG destLeft = std::max<LONG>(0, shiftX);
    const LONG destTop = std::max<LONG>(0, shiftY);
    const LONG destRight = std::min<LONG>(width, width + shiftX);
    const LONG destBottom = std::min<LONG>(height, height + shiftY);
    if (destRight <= destLeft || destBottom <= destTop)
    {
        // The cached content is entirely outside the frame.
        return true;
    }

    return ::BitBlt(
               frameDc,
               destLeft,
               destTop,
               destRight - destLeft,
               destBottom - destTop,
               _layerCache.Get(),
               destLeft - shiftX,
               destTop - shiftY,
               SRCCOPY) != 0;
}

HRESULT CMapWinGISControl::DrawLayersAndUpdateCache(
    HDC frameDc,
    const RECT& frameBounds,
    const mwg::rendering::MapRenderScene& scene,
    const mwg::Viewport& viewport,
    const bool useCache,
    const bool retainRendererBuffers)
{
    if (!useCache)
    {
        return _renderer.Draw(frameDc, frameBounds, scene, viewport, retainRendererBuffers);
    }

    const int width = viewport.Width();
    const int height = viewport.Height();
    if (!_layerCache.Resize(width, height))
    {
        // Without a cache the layers are drawn straight into the frame; the
        // next draw retries the allocation.
        return _renderer.Draw(frameDc, frameBounds, scene, viewport, retainRendererBuffers);
    }

    HDC cacheDc = _layerCache.Get();
    const RECT cacheBounds{0, 0, width, height};
    if (::FillRect(
            cacheDc,
            &cacheBounds,
            ::GetSysColorBrush(COLOR_WINDOW)) == 0)
    {
        return _renderer.Draw(frameDc, frameBounds, scene, viewport, retainRendererBuffers);
    }

    const HRESULT result = _renderer.Draw(cacheDc, cacheBounds, scene, viewport, retainRendererBuffers);
    if (FAILED(result))
    {
        _layerCacheValid = false;
        return result;
    }

    _layerCacheViewport = viewport;
    _layerCacheBackground = ::GetSysColor(COLOR_WINDOW);
    _layerCacheValid = true;

    if (::BitBlt(
            frameDc,
            frameBounds.left,
            frameBounds.top,
            width,
            height,
            cacheDc,
            0,
            0,
            SRCCOPY) != 0)
    {
        return result;
    }

    // A blit between different devices (printer or metafile targets) can
    // fail; present the layers by drawing straight to the target.
    _layerCacheValid = false;
    return _renderer.Draw(frameDc, frameBounds, scene, viewport, retainRendererBuffers);
}

HRESULT CMapWinGISControl::OnDraw(ATL_DRAWINFO& drawInfo)
{
    if (drawInfo.hdcDraw == nullptr || drawInfo.prcBounds == nullptr)
    {
        return E_POINTER;
    }

    const RECT bounds{
        drawInfo.prcBounds->left,
        drawInfo.prcBounds->top,
        drawInfo.prcBounds->right,
        drawInfo.prcBounds->bottom};

    const LONGLONG width = static_cast<LONGLONG>(bounds.right) - bounds.left;
    const LONGLONG height = static_cast<LONGLONG>(bounds.bottom) - bounds.top;
    const bool drawable = width > 0 && height > 0 &&
        width <= mwg::Viewport::kMaxDimension && height <= mwg::Viewport::kMaxDimension;
    const mwg::Viewport& clientViewport = _view.GetViewport();
    const bool alternateSize =
        width != clientViewport.Width() || height != clientViewport.Height();
    if (!alternateSize)
    {
        _tileAttributionBoundsValid = false;
    }

    // Only a successful, drawable, client-sized draw presents the pending
    // layer frame; failed, prints, and scaled draws leave deferred mesh
    // publication waiting.
    const auto presented = [&](const HRESULT result) -> HRESULT
    {
        if (SUCCEEDED(result) && drawable && !alternateSize)
        {
            OnLayerFramePresented();
        }
        return result;
    };

    // Printing, metafiles, and scaled draws must not resize or retain memory
    // in the interactive screen buffers. Their frame and OpenGL staging
    // storage are temporary and released when this draw returns.
    mwg::activex::FrameBuffer temporaryFrameBuffer;
    mwg::activex::FrameBuffer& frameBuffer =
        alternateSize ? temporaryFrameBuffer : _frameBuffer;

    // Compose the frame in an offscreen buffer and present it with a single
    // blit, so the visible surface never shows the background erase or a
    // partially drawn frame. Drawing straight to the target device context
    // is the fallback for sizes the buffer cannot hold.
    const bool buffered = drawable &&
        frameBuffer.Resize(
            static_cast<int>(width),
            static_cast<int>(height));
    HDC frameDc = buffered ? frameBuffer.Get() : drawInfo.hdcDraw;
    RECT frameBounds = buffered
        ? RECT{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)}
        : bounds;

    // The cache holds a viewport-sized bitmap that is blitted at the frame
    // origin; it is only valid while the frame is the offscreen buffer. A
    // failed presentation blit switches to the target DC and bounds, and
    // must not use the cache.
    bool useLayerCache = buffered && !alternateSize;

    const auto renderFrame = [&]() -> HRESULT
    {
        if (::FillRect(
                frameDc,
                &frameBounds,
                ::GetSysColorBrush(COLOR_WINDOW)) == 0)
        {
            return E_FAIL;
        }

        // Only the interactive frame updates the rendering status; prints
        // and scaled draws must not change what the screen reports.
        if (!drawable)
        {
            if (!alternateSize)
            {
                _renderer.MarkFrameNotRendered(
                    L"The view has no drawable area of a supported size.");
            }
            return S_OK;
        }

        try
        {
            (void)EnsureTileUpdateDispatch();
            const mwg::rendering::MapRenderScene& liveScene = _view.Scene();
            mwg::rendering::MapRenderScene printScene;
            const mwg::rendering::MapRenderScene* scene = &liveScene;
            if (alternateSize)
            {
                printScene = liveScene;
                scene = &printScene;
            }
            // Printing and scaled draws use a snapshot, never the live viewport.
            mwg::Viewport viewport = _view.GetViewport();
            const mwg::Extent liveExtent = viewport.VisibleExtent();
            viewport.SetSize(static_cast<int>(width), static_cast<int>(height));
            if (alternateSize && liveExtent.IsValid())
            {
                // Scale what the screen shows to the target: a print or a
                // larger metafile must not reveal more of the map at screen
                // resolution.
                (void)viewport.FitExtent(liveExtent);
            }
            if (!viewport.HasView())
            {
                (void)viewport.FitExtent(_view.GetMap().GetExtent(), mwg::MapView::kDefaultPadding);
            }
            const bool hasBackgroundTiles =
                scene->backgroundTiles != nullptr &&
                !scene->backgroundTiles->Empty();
            if ((!scene->layers.empty() || hasBackgroundTiles) &&
                viewport.IsValid())
            {
                HRESULT drawResult = S_OK;
                if (useLayerCache && TryBlitCachedLayers(frameDc, viewport))
                {
                    DrawTileAttribution(frameDc, frameBounds, !alternateSize);
                    return drawResult;
                }
                drawResult = DrawLayersAndUpdateCache(
                    frameDc,
                    frameBounds,
                    *scene,
                    viewport,
                    useLayerCache,
                    !alternateSize);
                if (SUCCEEDED(drawResult))
                {
                    DrawTileAttribution(frameDc, frameBounds, !alternateSize);
                }
                return drawResult;
            }
            if (!alternateSize)
            {
                _renderer.MarkFrameNotRendered(
                    scene->layers.empty()
                        ? EmptySceneDiagnostic(*scene)
                        : L"The view is not valid for rendering.");
            }
            DrawTileAttribution(frameDc, frameBounds, !alternateSize);
            return S_OK;
        }
        catch (const std::bad_alloc&)
        {
            return E_OUTOFMEMORY;
        }
        catch (const std::exception& exception)
        {
            ::OutputDebugStringA(exception.what());
            return E_FAIL;
        }
        catch (...)
        {
            ::OutputDebugStringW(L"MapWinGIS: unexpected exception while drawing the map.\n");
            return E_UNEXPECTED;
        }
    };

    if (buffered)
    {
        const HRESULT result = renderFrame();
        if (FAILED(result))
        {
            return result;
        }
        if (!alternateSize)
        {
            DrawMouseZoomRectangle(frameDc, frameBounds);
        }
        if (::BitBlt(
                drawInfo.hdcDraw,
                bounds.left,
                bounds.top,
                static_cast<int>(width),
                static_cast<int>(height),
                frameDc,
                0,
                0,
                SRCCOPY) != 0)
        {
            return presented(result);
        }

        // A blit between different devices (printer or metafile targets)
        // can fail; present the frame by drawing straight to the target.
        frameDc = drawInfo.hdcDraw;
        frameBounds = bounds;
        useLayerCache = false;
    }

    const HRESULT result = renderFrame();
    if (SUCCEEDED(result) && !alternateSize)
    {
        DrawMouseZoomRectangle(frameDc, frameBounds);
    }
    return presented(result);
}

LRESULT CMapWinGISControl::OnEraseBkgnd(
    UINT,
    WPARAM,
    LPARAM,
    BOOL& handled)
{
    // OnDraw paints an opaque frame over the whole bounds, so erasing the
    // background first would only flash the host's color through.
    handled = TRUE;
    return 1;
}

CMapWinGISControl::~CMapWinGISControl()
{
    (void)_view.RemoveLayerChangeObserver(_layerChangeObserverId);
    CancelMousePan();
    CancelMouseZoom();
    _renderer.InvalidateSceneCache();
    _renderer.ConfigureFillMeshPreparation(nullptr, nullptr);
    _view.SetTileUpdateCallback(nullptr, nullptr);
    if (_fillMeshPreparationDispatch != nullptr)
    {
        _fillMeshPreparationDispatch->Destroy();
    }
    if (_tileUpdateDispatch != nullptr)
    {
        _tileUpdateDispatch->Destroy();
    }
    _gdalEvents.Shutdown();
}
