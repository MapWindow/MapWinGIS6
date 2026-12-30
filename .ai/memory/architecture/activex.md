# ActiveX architecture

The OCX is the COM and host-integration boundary around Core. Its control owns
one `mwg::MapView`; it forwards host size and drawing work to that view and
passes the resulting scene to the renderer. Dataset ownership and map state
remain in Core.

## Automation contracts

- `IMapWinGISControl` through `IMapWinGISControl6` are versioned derived
  interfaces with distinct IIDs.
  Do not add vtable members to a published interface or change its IID.
  Extend the contract with a new derived interface when needed.
- The default control interface is `IMapWinGISControl7`. `IMapWinGISControl5`
  adds asynchronous vector loading to `IMapWinGISControl4`; `IMapWinGISControl6`
  adds `MouseMode` with v6 values `Pan=0`, `ZoomIn=1`, and `ZoomOut=2`,
  deliberately different from v5 `tkCursorMode`. `IMapWinGISControl7` adds
  stable-ID layer removal, reordering, names, visibility, metadata, and the
  layer change events at DISPIDs 3-8 without changing earlier contracts. The
  independent generic GDAL capability uses `IMapWinGISControlGdal`, and both
  operation types use the separate `IMapWinGISControlEvents` dispinterface.
- Projection facts and operations use the independent
  `IMapWinGISControlProjection` dispatch interface. It maps WKT and EPSG values
  between COM and Core. Hosts own mismatch prompts. The OCX never owns that
  user-policy decision.
- `IMapWinGISControlTiles` is a separate dispatch interface for tile visibility,
  provider and selected zoom information, cache configuration and clearing,
  and attribution metadata. The control configures a per-user SQLite path and
  forwards tile state to the one Core `MapView`; it does not duplicate the tile
  manager. The active provider's attribution badge is drawn after
  backend/cached frame composition and remains visible when tiles are hidden.
- `IMapWinGISControlTiles2` extends that interface with a new IID while
  preserving the original interface and IID. It exposes registered-provider
  enumeration and selection, custom Web Mercator XYZ/TMS registration, and
  selectable zoom bounds. `MapView` owns the provider registry and active tile
  model; ActiveX only marshals the automation contract.
- `IMapWinGISControlDiagnostics` is a separate dispatch capability for draining,
  clearing, and logging the bounded diagnostic stream used by the control and
  tile subsystem. Tile diagnostics remain backend-neutral in Core.
- These are new v6 interfaces, not the MapWinGIS 5 type-library contracts.
  The current control does not claim v5 binary compatibility.
- Keep COM conversions and COM error translation at this boundary. Core
  exceptions are translated for supported automation calls.

## Rendering and lifetime

The ActiveX rendering coordinator selects a backend for a Core render scene.
GDI is the CPU fallback; OpenGL has a narrower supported-scene range and can
fall back to GDI. With the `Automatic` preference, a Fill-mode frame whose
layers have no fill meshes yet is painted with GDI (reported via
`RenderingBackend`/`RenderingStatus`) so the paint path never triangulates.
The control queues immutable layer scenes to the OpenGL renderer's background
coordinator, which uses bounded parallel polygon preparation. A posted
message publishes results on the owner thread and invalidates the layer
frame; the next Automatic frame can select OpenGL. Cache publication checks
the stable layer ID, scene identity, and generation token, so cancellation or
replacement discards stale work. Only direct draws with an explicit `OpenGL`
preference retain the synchronous lazy fallback for callers that have not
queued background preparation. Backends consume Core-produced geometry and
do not own datasets or view state. The OCX owns the host-specific rendering
resources.
The control composes ordinary screen frames in an offscreen DIB-section
`FrameBuffer` and presents them with a single `BitBlt`; alternate-size
printing/scaled draws use temporary buffers. During a drag, the cached layer
frame is reused only for whole-pixel offsets; fractional or out-of-frame shifts
fall back to rendering. `WM_ERASEBKGND` is suppressed because `OnDraw` paints
an opaque frame.

Alternate-size draws use a temporary OpenGL renderer, preserving both the
screen CPU staging allocation and its GPU framebuffer. Clearing the screen
staging vector for a temporary draw loses that allocation even when the next
screen frame uses a cached blit. After a lost context is released, failed
replacement initialization must retain its failure state for the 60-draw
retry delay. A size change bypasses the delay.
See `OpenGlVectorLayerRenderer::Draw` and the renderer/control regression tests.

The OpenGL fill-mesh cache belongs to the renderer and is shared with
temporary renderers. It is keyed by `LayerId` and the immutable scene identity:
reordering, hiding, viewport changes, and backend selection preserve entries,
while a changed scene for one layer invalidates only that entry. The coordinator
prunes removed IDs before every backend choice, and explicit layer or scene
invalidation cancels pending work and releases the retained CPU mesh storage.

The screen OpenGL renderer also caches context-local vertex and index buffers
for immutable layer geometry when OpenGL 1.5 or
`GL_ARB_vertex_buffer_object` is available. Stored vertices are localized to
one origin for the layer, so pan and zoom change a model-view transform without
reuploading coordinates. Scene changes and explicit invalidation release the
affected buffers; the client-array path remains the fallback. Temporary
renderers share CPU fill meshes but own separate GPU buffers because buffer
names belong to their OpenGL contexts. A framebuffer readback remains required
for GDI presentation, but the bottom-up BGRA buffer can be passed to a
bottom-up DIB without a CPU row reversal. See
`OpenGlVectorLayerRenderer.cpp`.

Core objects are not thread-safe by default. The control serializes their use.
MSBuild compiles ActiveX-specific implementation units into
`MapWinGIS.ActiveX.Impl.lib`; CMake compiles the same shared source list into
the native test executable. Both paths allow renderer and conversion tests
without requiring COM activation.

Alternate-size draws (printing, scaled metafiles) fit the live visible extent
into the target size, so they show what the screen shows instead of the
viewport's scale at a different pixel size.

GDAL notifications are delivered one drained batch per dispatch message.
Notifications queued while sinks run post their own wake, and a wake consumed
by a sink's nested message pump is re-posted after the batch. Do not
reintroduce a drain-until-empty loop: it keeps the STA thread busy for as long
as an operation reports progress.

Terminal notification delivery is tracked separately from operation
completion. Suspending or recreating the dispatch window requeues only
undelivered completions; a callback already delivered to the owner thread must
not be fired again, while an undelivered completion must remain available.

Test-only exports such as `MapWinGISControlSetVectorPreparationHookForTesting`
exist only when `MWG_ACTIVEX_TEST_HOOKS` is defined
(`MWG_ENABLE_ACTIVEX_TEST_HOOKS` in CMake, which defaults to `MWG_BUILD_TESTS`;
Release CMake workflows explicitly disable it. `MwgEnableActiveXTestHooks` in
MSBuild defaults to Debug and is explicitly disabled for Release builds. Tests
that need hooks skip when absent.

Managed presentation uses the public COM boundary. `MapWinGIS.Controls`
keeps interop declarations and its COM event subscriptions inside
`ComLayerMapAdapter`; layer-control code consumes only `ILayerMapAdapter`
snapshots and the stable map API. Use `ComEventsHelper` for the real OCX's
`IMapWinGISControlEvents` connection point: a hand-written managed sink did not
produce a usable `IDispatch` against this ActiveX implementation. Layer events
are treated as potentially off-thread and marshaled to the bound WinForms
control before UI work. Detaching or owner disposal removes every event
handler, so the control does not keep a stale COM sink alive. See
`src/CSharp/MapWinGIS.Controls/ComLayerMapAdapter.cs` and `LayerControl.cs`.

## Current limits

The control exposes a deliberately small v6 automation API. It does not expose
the broad MapWinGIS 5 map, layer, shape, event, or editing surface. Projection
automation can probe, report, and change display projections, but it does not
write transformed source data. Backend support differs: GDI
draws the original rings with an alternate fill rule,
while OpenGL fill draws require triangle meshes. Normal Core scene
creation is mesh-free; OpenGL fills prepare missing meshes lazily and fall
back to GDI if preparation fails or an explicitly prepared mesh is unusable.
GDI fills the original rings. Finite transformed coordinates are clipped to
an expanded safe device range before integer conversion; the host clip removes
the offscreen margin. A non-finite transformed vertex still invalidates the
whole layer. The OpenGL renderer also has an outline mode that draws those
rings without triangulation.
Consult the current implementation and architecture documentation before
assuming a capability or compatibility guarantee.

## References

- [Architecture documentation](../../../docs/ARCHITECTURE.md#activex-and-rendering-architecture)
- [Porting and compatibility guidance](../../../docs/PORTING.md#current-activex-compatibility-boundary)
- [COM interface definitions](../../../src/MapWinGIS.ActiveX/MapWinGIS.ActiveX.idl)
- [Control declaration](../../../src/MapWinGIS.ActiveX/MapWinGISControl.h)
- [ActiveX test project](../../../tests/MapWinGIS.ActiveX.Tests/MapWinGIS.ActiveX.Tests.vcxproj)
