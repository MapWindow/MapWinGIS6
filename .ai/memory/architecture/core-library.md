# Core library

`MapWinGIS.Core.dll` is the native C++ library for GIS data and reusable map
behavior. It has no COM, ATL, MFC, windowing, or graphics API dependency.
Public headers are grouped under `include/mapwingis/<area>/`; implementations
mirror them under `src/<area>/`, and non-public shared code belongs in
`src/internal/`.

## API and ownership

Public APIs use namespace `mwg` and exported declarations. Public classes
commonly hide implementation details behind PImpl. Core owns its map and
dataset state with RAII and standard library ownership types; the ActiveX
layer should call those APIs rather than keep a second map model.

Operational failures use `CoreError` subclasses. A `TryX` API is for an
expected probe that may find no value; `std::optional` represents absence, not
operational failure. Core objects are not thread-safe unless their API says
otherwise.

## GDAL and rendering

Call `GdalEnvironment::Initialize()` before direct GDAL use. It configures
GDAL/PROJ runtime data deployed beside the Core DLL. Do not rely on
`GDAL_DATA` or `PROJ_LIB` environment variables. The GDAL error callback is
registered for process lifetime: Core pins its module and deliberately keeps
callback state alive until process exit, while forwarding diagnostics to a
host handler installed before initialization. GDAL datasets and execution
remain Core responsibilities; COM callbacks and host dispatch stay in
ActiveX.

Algorithm outputs need different completion rules. Runner-owned persistent
outputs pass a checked close before success. After successful finalization,
the runner tries all readers with the original access mode, then read-only.
An unavailable reader produces a warning and no returned dataset, not a failed
write. Anonymous
outputs retain their references for pipelines. Caller-supplied outputs remain
caller-owned, so the runner can check their flush but not their final close.
See `GdalAlgorithmRunner` and its output-failure and ownership tests.

`GdalOperationResult` snapshots named string outputs for report algorithms.
Pipeline aggregation must carry them forward alongside diagnostics. Retained
input datasets must be declared before the output dataset: reverse member
destruction then closes an output before releasing the datasets it depends on.

Core render scenes are owned, backend-neutral snapshots. They are distinct
from viewport state. `MapView` caches scenes and failure diagnostics by
`LayerId`, not by source identity. Duplicate map layers that share a source
need separate `InvalidateLayerScene` calls after an edit, or one
`InvalidateScene` call for the whole map. Invalidating a failed layer also
allows retrying its source. Visibility changes alone retain the cached result.

Layer scenes are immutable and shared: `LayerRenderScene::scene` is a
`std::shared_ptr<const VectorRenderScene>`, so composing a `MapRenderScene` or
handing a prepared scene to `MapView::AddLayer` does not copy geometry.
Renderers must treat a null scene as a failed layer. Scene building skips empty
geometry, converts supported point, line, and polygon members of geometry
collections, and counts unsupported or degenerate parts in
`VectorRenderScene::skippedGeometryCount`.

Background tile state is separate from vector layer identities. `TileLayer`
owns provider selection, visible requests, decoded-image retention, and
adaptive display-coordinate texture meshes. `MapRenderScene` carries the
immutable `backgroundTiles` snapshot before vector layers. `MapView` exposes an
explicit host opt-in (`EnableTileLayer`) so generic Core scene builds do not
implicitly perform HTTP; ActiveX opts in and uses a worker-safe update callback
to invalidate its owner-thread frame cache. GDI and OpenGL only consume the
shared RGBA image and mesh snapshot. See `TileLayer.h`, `TileRenderScene.h`,
and `MapWinGISControl.cpp`.

`MapView` automatically builds viewport-filtered layer scenes with a calculated
margin only when the OGR driver reports a native fast spatial filter. The
private layer cache records the processing extent and retains immutable
geometry and backend mesh identity while the visible extent remains inside it.
Drivers without a fast filter retain complete scenes rather than repeatedly
reading the whole source. Prepared scenes supplied through `AddLayer` are also
complete snapshots and have no processing-extent restriction. Filtered scene
construction must not replace a layer's cached full extent or feature count
with the selected subset. See `VectorRenderSceneOptions`,
`VectorLayerAccess::ForEachGeometry`, and `MapView.cpp`.

`Map` owns stable `LayerId` values, map-level display names, visibility, and
the ordered vector-layer collection. `MoveLayer` reorders `unique_ptr`
elements so references survive, and a removable `std::function` observer
stream reports committed collection changes synchronously on the mutating
thread. Core remains non-thread-safe; reentrant map mutation from an observer
is unsupported. See `Map.h`, `Map.cpp`, and the Map notification tests.

A `MapLayer` can set an independent display projection without modifying its
dataset. Scene construction inverse-transforms display-space spatial filters
to source coordinates, then transforms point, polyline, and polygon
coordinates, prepared polygon meshes, and extents into display coordinates.
`VectorRenderScene::features` retains the source-feature ranges into all
three geometry stores, including multipart geometry and geometry-collection
members, plus an index into a deduplicated table of complete drawing options.
Layer-owned categories compile OGR WHERE expressions once; Core resolves the
first enabled match while each source feature is alive, leaving renderers
backend-neutral and expression-free. The default layer style occupies scene
style index 0. `MapLayer::GetExtent` uses a densified bounds transform, and
`MapView` category mutations invalidate only the changed layer's scene before
publishing `CategoriesChanged`. GDI and OpenGL consume the resolved style table;
OpenGL retains style indices beside uploaded polygon, polyline, and point
geometry so viewport changes do not rebuild or restyle the buffers. Native
layers retain the original no-transform path. See `Map.cpp`, `MapView.cpp`,
`MapRenderScene.cpp`, `GdiVectorLayerRenderer.cpp`,
`OpenGlVectorLayerRenderer.cpp`, and `ProjectionTransform::TransformBounds`.

The Core `tiles/` area owns provider-independent matrix configuration, WinHTTP
transport, GDAL image decoding, RAM LRU caching, SQLite persistence, and a
bounded request scheduler. `TileManager` callbacks run on worker threads;
SQLite opens lazily on a worker's first request unless an explicit cache clear
opens it on the caller's thread. Renderers must consume shared decoded images
on their own thread-safe boundary. `MapView` also owns a provider registry
seeded with OpenStreetMap, provider selection, and selectable zoom bounds;
choosing a provider discards the active background tile layer but retains
provider-keyed cache entries. Its bounded diagnostic queue carries host and
tile messages without moving HTTP or database work into ActiveX. Attribution
remains an ActiveX drawing concern.
See `TileProvider.h`, `TileSource.h`, `TileCache.h`, `TileManager.h`,
`TileLayer.h`, and `MapView.h`.

## References

- [Architecture documentation](../../../docs/ARCHITECTURE.md#module-design)
- [Coding standards](../../../docs/CODING-STANDARDS.md#api-shape)
- [GDAL integration](../../../docs/gdal-integration.md)
- [MapView public API](../../../src/MapWinGIS.Core/include/mapwingis/map/MapView.h)
- [Core project](../../../src/MapWinGIS.Core/MapWinGIS.Core.vcxproj)
