// SPDX-License-Identifier: MPL-2.0

/**
 * @file MapWinGISControl.h
 * @brief Declares the COM-creatable MapWinGIS ActiveX control.
 *
 * Provides automation for vector loading, map navigation, GDAL operations,
 * rendering preferences, background tiles, and visible attribution. The control owns one
 * Core MapView, the only map and view state; it forwards host events to it
 * and draws its render scene through its viewport. Fill meshes for loaded
 * scenes are prepared in the background and completed on the control thread.
 */
#pragma once

#include "resource.h"

#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

#include <atlbase.h>
#include <atlcom.h>
#include <atlctl.h>
#include <atlacc.h>

#include "MapWinGIS.ActiveX_i.h"
#include "mapwingis/map/MapView.h"
#include "FrameBuffer.h"
#include "GdalDispatchWindow.h"
#include "GdalEventSource.h"
#include "MapInteractionController.h"
#include "VectorLayerRenderer.h"

namespace mwg::activex::testing
{
    class MapWinGISControlTestAccess;
}

class ATL_NO_VTABLE CMapWinGISControl :
    public ATL::CComObjectRootEx<ATL::CComSingleThreadModel>,
    public ATL::CComCoClass<CMapWinGISControl, &CLSID_MapWinGISControl>,
    public ATL::CComControl<CMapWinGISControl>,
    public ATL::IConnectionPointContainerImpl<CMapWinGISControl>,
    public ATL::IConnectionPointImpl<
        CMapWinGISControl,
        &DIID_IMapWinGISControlEvents,
        ATL::CComDynamicUnkArray>,
    public ATL::IOleControlImpl<CMapWinGISControl>,
    public ATL::IOleObjectImpl<CMapWinGISControl>,
    public ATL::IOleInPlaceActiveObjectImpl<CMapWinGISControl>,
    public ATL::IViewObjectExImpl<CMapWinGISControl>,
    public ATL::IOleInPlaceObjectWindowlessImpl<CMapWinGISControl>,
    public ATL::IPersistStreamInitImpl<CMapWinGISControl>,
    public ATL::IPersistPropertyBagImpl<CMapWinGISControl>,
    public ATL::IProvideClassInfo2Impl<
        &CLSID_MapWinGISControl,
        &DIID_IMapWinGISControlEvents,
        &LIBID_MapWinGISActiveXLib,
        0xFFFF,
        0xFFFF>,
    public ISupportErrorInfo,
    public ATL::IAccessibleImpl<CMapWinGISControl>,
    // Load the default dispatch type information from this OCX, not a
    // potentially older registered copy of the same type library.
    public ATL::IDispatchImpl<
        IMapWinGISControl7,
        &IID_IMapWinGISControl7,
        &LIBID_MapWinGISActiveXLib,
        0xFFFF,
        0xFFFF>,
    public ATL::IDispatchImpl<
        IMapWinGISControlGdal,
        &IID_IMapWinGISControlGdal,
        &LIBID_MapWinGISActiveXLib,
        0xFFFF,
        0xFFFF>,
    public ATL::IDispatchImpl<
        IMapWinGISControlProjection,
        &IID_IMapWinGISControlProjection,
        &LIBID_MapWinGISActiveXLib,
        0xFFFF,
        0xFFFF>,
    public ATL::IDispatchImpl<
        IMapWinGISControlLayerStyle2,
        &IID_IMapWinGISControlLayerStyle2,
        &LIBID_MapWinGISActiveXLib,
        0xFFFF,
        0xFFFF>,
    public ATL::IDispatchImpl<
        IMapWinGISControlTiles2,
        &IID_IMapWinGISControlTiles2,
        &LIBID_MapWinGISActiveXLib,
        0xFFFF,
        0xFFFF>,
    public ATL::IDispatchImpl<
        IMapWinGISControlDiagnostics,
        &IID_IMapWinGISControlDiagnostics,
        &LIBID_MapWinGISActiveXLib,
        0xFFFF,
        0xFFFF>
{
public:
    CMapWinGISControl();

    DECLARE_REGISTRY_RESOURCEID(IDR_MAPWINGISCONTROL)
    DECLARE_NOT_AGGREGATABLE(CMapWinGISControl)
    DECLARE_PROTECT_FINAL_CONSTRUCT()

    BEGIN_COM_MAP(CMapWinGISControl)
        COM_INTERFACE_ENTRY(IMapWinGISControl7)
        COM_INTERFACE_ENTRY(IMapWinGISControl6)
        COM_INTERFACE_ENTRY(IMapWinGISControl5)
        COM_INTERFACE_ENTRY(IMapWinGISControl4)
        COM_INTERFACE_ENTRY(IMapWinGISControl3)
        COM_INTERFACE_ENTRY(IMapWinGISControl2)
        COM_INTERFACE_ENTRY(IMapWinGISControl)
        COM_INTERFACE_ENTRY(IMapWinGISControlGdal)
        COM_INTERFACE_ENTRY(IMapWinGISControlProjection)
        COM_INTERFACE_ENTRY(IMapWinGISControlLayerStyle)
        COM_INTERFACE_ENTRY(IMapWinGISControlLayerStyle2)
        COM_INTERFACE_ENTRY(IMapWinGISControlTiles)
        COM_INTERFACE_ENTRY(IMapWinGISControlTiles2)
        COM_INTERFACE_ENTRY(IMapWinGISControlDiagnostics)
        COM_INTERFACE_ENTRY(IAccessible)
        COM_INTERFACE_ENTRY(ISupportErrorInfo)
        COM_INTERFACE_ENTRY(IProvideClassInfo)
        COM_INTERFACE_ENTRY(IProvideClassInfo2)
        COM_INTERFACE_ENTRY(IPersistPropertyBag)
        COM_INTERFACE_ENTRY(IConnectionPointContainer)
        COM_INTERFACE_ENTRY2(IDispatch, IMapWinGISControl7)
        COM_INTERFACE_ENTRY(IViewObjectEx)
        COM_INTERFACE_ENTRY(IViewObject2)
        COM_INTERFACE_ENTRY(IViewObject)
        COM_INTERFACE_ENTRY(IOleInPlaceObjectWindowless)
        COM_INTERFACE_ENTRY(IOleInPlaceObject)
        COM_INTERFACE_ENTRY2(IOleWindow, IOleInPlaceActiveObject)
        COM_INTERFACE_ENTRY(IOleObject)
        COM_INTERFACE_ENTRY(IOleControl)
        COM_INTERFACE_ENTRY(IOleInPlaceActiveObject)
        COM_INTERFACE_ENTRY(IPersistStreamInit)
        COM_INTERFACE_ENTRY2(IPersist, IPersistStreamInit)
    END_COM_MAP()

    BEGIN_CONNECTION_POINT_MAP(CMapWinGISControl)
        CONNECTION_POINT_ENTRY(DIID_IMapWinGISControlEvents)
    END_CONNECTION_POINT_MAP()

    BEGIN_PROP_MAP(CMapWinGISControl)
        PROP_ENTRY_TYPE("RenderingBackendPreference", 7, CLSID_NULL, VT_BSTR)
    END_PROP_MAP()

    BEGIN_MSG_MAP(CMapWinGISControl)
        MESSAGE_HANDLER(WM_CREATE, OnCreate)
        MESSAGE_HANDLER(WM_LBUTTONDOWN, OnLButtonDown)
        MESSAGE_HANDLER(WM_MOUSEMOVE, OnMouseMove)
        MESSAGE_HANDLER(WM_LBUTTONUP, OnLButtonUp)
        MESSAGE_HANDLER(WM_MOUSEWHEEL, OnMouseWheel)
        MESSAGE_HANDLER(WM_KEYDOWN, OnKeyDown)
        MESSAGE_HANDLER(WM_KEYUP, OnKeyUp)
        MESSAGE_HANDLER(WM_GETOBJECT, OnGetObject)
        MESSAGE_HANDLER(WM_SETFOCUS, OnSetFocus)
        MESSAGE_HANDLER(WM_KILLFOCUS, OnKillFocus)
        MESSAGE_HANDLER(WM_GETDLGCODE, OnGetDlgCode)
        MESSAGE_HANDLER(WM_SETCURSOR, OnSetCursor)
        MESSAGE_HANDLER(WM_CAPTURECHANGED, OnCaptureChanged)
        MESSAGE_HANDLER(WM_CANCELMODE, OnCancelMode)
        MESSAGE_HANDLER(WM_SIZE, OnSize)
        MESSAGE_HANDLER(WM_DESTROY, OnDestroy)
        MESSAGE_HANDLER(WM_ERASEBKGND, OnEraseBkgnd)
        CHAIN_MSG_MAP(ATL::CComControl<CMapWinGISControl>)
    END_MSG_MAP()

    DECLARE_VIEW_STATUS(VIEWSTATUS_SOLIDBKGND | VIEWSTATUS_OPAQUE)

    STDMETHOD(Load)(IStream* stream) override;
    STDMETHOD(InterfaceSupportsErrorInfo)(REFIID interfaceId) override;
    STDMETHOD(get_MouseMode)(LONG* mode) override;
    STDMETHOD(put_MouseMode)(LONG mode) override;
    STDMETHOD(TranslateAccelerator)(LPMSG message) override;
    STDMETHOD(get_accParent)(IDispatch** parent) override;
    STDMETHOD(get_accChildCount)(long* count) override;
    STDMETHOD(get_accChild)(VARIANT child, IDispatch** dispatch) override;
    STDMETHOD(get_accName)(VARIANT child, BSTR* name) override;
    STDMETHOD(get_accValue)(VARIANT child, BSTR* value) override;
    STDMETHOD(get_accDescription)(VARIANT child, BSTR* description) override;
    STDMETHOD(get_accRole)(VARIANT child, VARIANT* role) override;
    STDMETHOD(get_accState)(VARIANT child, VARIANT* state) override;
    STDMETHOD(get_accHelp)(VARIANT child, BSTR* help) override;
    STDMETHOD(get_accHelpTopic)(BSTR* topic, VARIANT child, long* context) override;
    STDMETHOD(get_accKeyboardShortcut)(VARIANT child, BSTR* shortcut) override;
    STDMETHOD(get_accFocus)(VARIANT* child) override;
    STDMETHOD(get_accSelection)(VARIANT* child) override;
    STDMETHOD(get_accDefaultAction)(VARIANT child, BSTR* action) override;
    STDMETHOD(accSelect)(long flags, VARIANT child) override;
    STDMETHOD(accLocation)(
        long* left,
        long* top,
        long* width,
        long* height,
        VARIANT child) override;
    STDMETHOD(accNavigate)(long direction, VARIANT start, VARIANT* end) override;
    STDMETHOD(accHitTest)(long left, long top, VARIANT* child) override;
    STDMETHOD(accDoDefaultAction)(VARIANT child) override;
    STDMETHOD(put_accName)(VARIANT, BSTR) override;
    STDMETHOD(put_accValue)(VARIANT, BSTR) override;
    STDMETHOD(get_CoreInitialized)(VARIANT_BOOL* initialized) override;
    STDMETHOD(LoadVectorDataset)(BSTR path) override;
    STDMETHOD(ClearLayers)() override;
    STDMETHOD(get_LayerLoaded)(VARIANT_BOOL* loaded) override;
    STDMETHOD(get_FeatureCount)(LONGLONG* count) override;
    STDMETHOD(get_RenderingBackend)(BSTR* backend) override;
    STDMETHOD(get_RenderingStatus)(BSTR* status) override;
    STDMETHOD(get_RenderingBackendPreference)(BSTR* preference) override;
    STDMETHOD(put_RenderingBackendPreference)(BSTR preference) override;
    STDMETHOD(FitToMap)() override;
    STDMETHOD(ZoomIn)(DOUBLE factor) override;
    STDMETHOD(ZoomOut)(DOUBLE factor) override;
    STDMETHOD(Pan)(DOUBLE deltaX, DOUBLE deltaY) override;
    STDMETHOD(ZoomAt)(DOUBLE x, DOUBLE y, DOUBLE factor) override;
    STDMETHOD(ZoomToLayer)(LONGLONG layerId) override;
    STDMETHOD(get_LayerCount)(LONG* count) override;
    STDMETHOD(LoadVectorDatasetEx)(BSTR path, LONGLONG* layerId) override;
    STDMETHOD(BeginLoadVectorDataset)(BSTR path, LONGLONG* operationId) override;
    STDMETHOD(CancelLoadVectorDataset)(LONGLONG operationId) override;
    STDMETHOD(EndLoadVectorDataset)(
        LONGLONG operationId,
        VARIANT_BOOL* succeeded,
        VARIANT_BOOL* cancelled,
        LONGLONG* layerId,
        BSTR* summary,
        BSTR* diagnostics) override;
    STDMETHOD(GetLayerId)(LONG index, LONGLONG* layerId) override;
    STDMETHOD(RemoveLayer)(LONGLONG layerId) override;
    STDMETHOD(MoveLayer)(LONGLONG layerId, LONG newPosition) override;
    STDMETHOD(GetLayerName)(LONGLONG layerId, BSTR* name) override;
    STDMETHOD(SetLayerName)(LONGLONG layerId, BSTR name) override;
    STDMETHOD(GetLayerVisible)(LONGLONG layerId, VARIANT_BOOL* visible) override;
    STDMETHOD(SetLayerVisible)(LONGLONG layerId, VARIANT_BOOL visible) override;
    STDMETHOD(GetLayerPosition)(LONGLONG layerId, LONG* position) override;
    STDMETHOD(GetLayerGeometryType)(LONGLONG layerId, LONG* geometryType) override;
    STDMETHOD(GetLayerFeatureCount)(LONGLONG layerId, LONGLONG* count) override;
    STDMETHOD(GetLayerSourcePath)(LONGLONG layerId, BSTR* path) override;
    STDMETHOD(GetLayerKind)(LONGLONG layerId, LayerKind* kind) override;
    STDMETHOD(GetLayerDrawingOptions)(
        LONGLONG layerId,
        OLE_COLOR* fillColor,
        LONG* fillTransparency,
        VARIANT_BOOL* fillVisible,
        OLE_COLOR* outlineColor,
        LONG* outlineTransparency,
        LONG* outlineWidth,
        VARIANT_BOOL* outlineVisible,
        LONG* lineWidth,
        VARIANT_BOOL* lineVisible,
        LONG* pointDiameter,
        LONG* pointOutlineWidth,
        VARIANT_BOOL* pointVisible) override;
    STDMETHOD(SetLayerDrawingOptions)(
        LONGLONG layerId,
        OLE_COLOR fillColor,
        LONG fillTransparency,
        VARIANT_BOOL fillVisible,
        OLE_COLOR outlineColor,
        LONG outlineTransparency,
        LONG outlineWidth,
        VARIANT_BOOL outlineVisible,
        LONG lineWidth,
        VARIANT_BOOL lineVisible,
        LONG pointDiameter,
        LONG pointOutlineWidth,
        VARIANT_BOOL pointVisible) override;
    STDMETHOD(get_MapProjection)(BSTR* wkt) override;
    STDMETHOD(put_MapProjection)(BSTR wkt) override;
    STDMETHOD(get_MapEpsg)(LONG* epsg) override;
    STDMETHOD(LayerProjection)(LONGLONG layerId, BSTR* wkt) override;
    STDMETHOD(LayerEpsg)(LONGLONG layerId, LONG* epsg) override;
    STDMETHOD(ProbeVectorProjection)(
        BSTR path,
        LONG* epsg,
        BSTR* wkt,
        VARIANT_BOOL* matchesMapProjection) override;
    STDMETHOD(ReprojectLayer)(LONGLONG layerId) override;
    STDMETHOD(ClearLayerReprojection)(LONGLONG layerId) override;
    STDMETHOD(LayerDisplayProjection)(LONGLONG layerId, BSTR* wkt) override;
    STDMETHOD(LayerDisplayEpsg)(LONGLONG layerId, LONG* epsg) override;
    STDMETHOD(get_TileLayerVisible)(VARIANT_BOOL* visible) override;
    STDMETHOD(put_TileLayerVisible)(VARIANT_BOOL visible) override;
    STDMETHOD(get_TileProviderId)(BSTR* providerId) override;
    STDMETHOD(get_TileProviderName)(BSTR* providerName) override;
    STDMETHOD(get_TileZoom)(LONG* zoom) override;
    STDMETHOD(get_TileMemoryCacheBytes)(LONGLONG* bytes) override;
    STDMETHOD(put_TileMemoryCacheBytes)(LONGLONG bytes) override;
    STDMETHOD(get_TileDiskCacheBytes)(LONGLONG* bytes) override;
    STDMETHOD(put_TileDiskCacheBytes)(LONGLONG bytes) override;
    STDMETHOD(get_TileDiskCachePath)(BSTR* path) override;
    STDMETHOD(put_TileDiskCachePath)(BSTR path) override;
    STDMETHOD(ClearTileCache)() override;
    STDMETHOD(get_TileAttribution)(BSTR* attribution) override;
    STDMETHOD(get_TileAttributionUrl)(BSTR* url) override;
    STDMETHOD(get_TileProviderCount)(LONG* count) override;
    STDMETHOD(GetTileProviderId)(LONG index, BSTR* providerId) override;
    STDMETHOD(SelectTileProvider)(BSTR providerId) override;
    STDMETHOD(RegisterTileProvider)(
        BSTR id,
        BSTR name,
        BSTR urlTemplate,
        LONG epsg,
        TileAddressingScheme addressingScheme,
        LONG minZoom,
        LONG maxZoom,
        BSTR attribution,
        BSTR attributionUrl) override;
    STDMETHOD(get_TileZoomMin)(LONG* zoom) override;
    STDMETHOD(put_TileZoomMin)(LONG zoom) override;
    STDMETHOD(get_TileZoomMax)(LONG* zoom) override;
    STDMETHOD(put_TileZoomMax)(LONG zoom) override;
    STDMETHOD(DrainDiagnosticMessages)(SAFEARRAY** messages) override;
    STDMETHOD(ClearDiagnosticMessages)() override;
    STDMETHOD(LogDiagnostic)(BSTR message) override;
    STDMETHOD(BeginGdalOperation)(
        BSTR algorithmPath,
        SAFEARRAY* arguments,
        LONGLONG* operationId) override;
    STDMETHOD(CancelGdalOperation)(LONGLONG operationId) override;
    STDMETHOD(EndGdalOperation)(
        LONGLONG operationId,
        VARIANT_BOOL* succeeded,
        VARIANT_BOOL* cancelled,
        LONG* errorCode,
        LONG* callbackErrorCode,
        BSTR* callbackError,
        BSTR* summary,
        BSTR* diagnostics,
        SAFEARRAY** warnings) override;
    STDMETHOD(Close)(DWORD saveOption) override;
    STDMETHOD(SetClientSite)(IOleClientSite* clientSite) override;
    STDMETHOD(SetObjectRects)(LPCRECT position, LPCRECT clip) override;

    LRESULT OnCreate(UINT, WPARAM, LPARAM, BOOL& handled);
    LRESULT OnLButtonDown(UINT, WPARAM, LPARAM, BOOL& handled);
    LRESULT OnMouseMove(UINT, WPARAM, LPARAM, BOOL& handled);
    LRESULT OnLButtonUp(UINT, WPARAM, LPARAM, BOOL& handled);
    LRESULT OnMouseWheel(UINT, WPARAM, LPARAM, BOOL& handled);
    LRESULT OnKeyDown(UINT, WPARAM, LPARAM, BOOL& handled);
    LRESULT OnKeyUp(UINT, WPARAM, LPARAM, BOOL& handled);
    LRESULT OnGetObject(UINT, WPARAM, LPARAM, BOOL& handled);
    LRESULT OnSetFocus(UINT, WPARAM, LPARAM, BOOL& handled);
    LRESULT OnKillFocus(UINT, WPARAM, LPARAM, BOOL& handled);
    LRESULT OnGetDlgCode(UINT, WPARAM, LPARAM, BOOL& handled);
    LRESULT OnSetCursor(UINT, WPARAM, LPARAM, BOOL& handled);
    LRESULT OnCaptureChanged(UINT, WPARAM, LPARAM, BOOL& handled);
    LRESULT OnCancelMode(UINT, WPARAM, LPARAM, BOOL& handled);
    LRESULT OnSize(UINT, WPARAM, LPARAM, BOOL& handled);
    LRESULT OnGdalDispatch(UINT, WPARAM, LPARAM, BOOL& handled);
    LRESULT OnDestroy(UINT, WPARAM, LPARAM, BOOL& handled);
    LRESULT OnEraseBkgnd(UINT, WPARAM, LPARAM, BOOL& handled);
    static void DispatchGdalNotifications(void* control) noexcept;
    static void DispatchFillMeshPreparation(void* control) noexcept;
    void DispatchLayerChange(const mwg::MapLayerChange& change) noexcept;
    void QueueLayerChange(const mwg::MapLayerChange& change) noexcept;
    void FlushLayerChanges() noexcept;
    void DiscardLayerChanges(std::size_t firstChange = 0) noexcept;
    HRESULT OnDraw(ATL_DRAWINFO& drawInfo);
    ~CMapWinGISControl();

private:
    friend class mwg::activex::testing::MapWinGISControlTestAccess;

    struct VectorLoadState;
    HRESULT LoadVectorDatasetImpl(BSTR path, LONGLONG* layerId, REFIID sourceIid);
    static void CompleteVectorLoad(void* context, std::uint64_t operationId) noexcept;
    void CompleteVectorLoad(std::uint64_t operationId) noexcept;

    /// Resizes the view to a host size, clamped to the supported range, and
    /// returns true when the frame must be redrawn.
    bool ResizeView(LONG width, LONG height) noexcept;
    bool CaptureMouse() noexcept;
    void ReleaseMouseCapture() noexcept;
    void CancelInteraction() noexcept;
    void UpdateInteractionCursor() noexcept;
    void SetSpaceOverride(bool down) noexcept;
    void CancelMousePan() noexcept;
    /// Resets drag state before releasing capture; does not request a redraw.
    void CancelMouseZoom() noexcept;
    /// Completes a drag on button-up and applies zoom only when the rectangle
    /// is at least 4x4 pixels; requests a redraw to erase the overlay.
    void EndMouseZoom(bool applyZoom) noexcept;
    /// Clamps drag endpoints to the viewport edges; the far edge is an
    /// exclusive pixel bound.
    [[nodiscard]] POINT ClampMousePointToViewport(POINT point) const noexcept;
    /// Draws the active drag rectangle relative to the supplied frame bounds.
    void DrawMouseZoomRectangle(HDC dc, const RECT& bounds) const noexcept;
    void DrawTileAttribution(HDC dc, const RECT& bounds, bool interactive) noexcept;
    bool OpenTileAttribution() noexcept;

    /// Ends an active drag pan through every termination path (button-up,
    /// capture loss, cancel mode, button released): stops panning,
    /// invalidates the layer cache so the final view is rasterized, and
    /// requests a redraw.
    void EndMousePan() noexcept;

    bool GetMousePoint(LPARAM lParam, bool screenCoordinates, POINT& point) const noexcept;

    /// Drops the cached layer frame; the next draw re-renders the layers
    /// into the cache. Called when layers, the view (except a drag pan), the
    /// viewport size, or the backend preference changes.
    void InvalidateLayerCache() noexcept;

    /// Records that a client-sized frame was drawn after the last layer
    /// change and resumes fill-mesh publication deferred until then.
    void OnLayerFramePresented() noexcept;
    bool EnsureFillMeshPreparationDispatch() noexcept;
    void PrepareFillMeshesInBackground() noexcept;
    static bool WakeFillMeshPreparation(void* context) noexcept;
    bool EnsureTileUpdateDispatch() noexcept;
    static bool WakeTileUpdate(void* context) noexcept;
    static void DispatchTileUpdate(void* control) noexcept;

    /// Paints the cached layer frame over the already-cleared frame device
    /// context, shifted to the viewport's current view when only the center
    /// moved (a drag pan). Returns true when the cache could be used; false
    /// when the layers must be re-rendered (cache miss, resize, zoom, or a
    /// clamped, sub-pixel pan).
    bool TryBlitCachedLayers(HDC frameDc, const mwg::Viewport& viewport) noexcept;

    /// Draws the layers for the viewport, refreshing the layer cache when
    /// useCache holds. Falls back to drawing straight to frameDc when the
    /// cache cannot be allocated or the cached frame cannot be blitted.
    [[nodiscard]] HRESULT DrawLayersAndUpdateCache(
        HDC frameDc,
        const RECT& frameBounds,
        const mwg::rendering::MapRenderScene& scene,
        const mwg::Viewport& viewport,
        bool useCache,
        bool retainRendererBuffers);

    mwg::MapView _view;
    mwg::activex::MapInteractionController _interaction;
    LONGLONG _featureCount = 0;
    std::unordered_map<std::uint64_t, LONGLONG> _layerFeatureCounts;
    mwg::activex::FrameBuffer _frameBuffer;
    mwg::activex::FrameBuffer _layerCache;
    mwg::Viewport _layerCacheViewport;

    /// COLOR_WINDOW the cached frame was rendered with; a system-color or
    /// high-contrast change makes the cache unusable.
    COLORREF _layerCacheBackground = 0;

    bool _layerCacheValid = false;

    /// A layer change has not been presented by a client-sized draw yet.
    bool _layerFramePending = false;

    /// Fill-mesh publication and OpenGL warm-up wait for the pending frame.
    bool _fillMeshPublicationDeferred = false;
    std::shared_ptr<mwg::activex::GdalDispatchWindow>
        _fillMeshPreparationDispatch;
    std::shared_ptr<mwg::activex::GdalDispatchWindow> _tileUpdateDispatch;
    mwg::activex::VectorLayerRenderer _renderer;
    mwg::activex::GdalEventSource _gdalEvents;
    mwg::MapLayerChangeObserverId _layerChangeObserverId = 0;
    std::vector<mwg::MapLayerChange> _pendingLayerChanges;
    bool _flushingLayerChanges = false;
    std::unordered_map<
        std::uint64_t,
        std::shared_ptr<VectorLoadState>> _vectorLoadOperations;
    POINT _lastPanPoint{};
    bool _isPanning = false;
    POINT _mouseZoomStart{};
    POINT _mouseZoomEnd{};
    bool _isMouseZooming = false;
    RECT _tileAttributionBounds{};
    bool _tileAttributionBoundsValid = false;
    bool _tileAttributionFocused = false;
    bool _tileAttributionReverseEntryPending = false;
};
