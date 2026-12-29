# ActiveX and Rendering Investigation

Historical Phase 0 findings for the ActiveX Control and Modern Rendering
Architecture plan. This file preserves the pre-implementation evidence and
decisions. It describes the code as it existed before the ActiveX rendering
work; see [ARCHITECTURE.md](ARCHITECTURE.md) and [BUILDING.md](BUILDING.md) for
the implemented state.

## What existed

At Phase 0, `MapWinGIS.Core.dll` was a native C++20 DLL with GDAL setup and
execution support and OGR-backed vector dataset and layer access. Core had no
COM, ATL, MFC, or rendering dependency.

The public vector API could open a dataset, enumerate layers, inspect extents
and attributes, and read feature geometry as WKT. It had no map/layer state
model, raster-layer API, coordinate-level geometry API, or renderer. Tests
could create a raster directly with GDAL, but this was test fixture code rather
than a core raster API. GDAL had to be initialized through `GdalEnvironment`.

The build already defined Debug and Release for Win32 and x64 and used vcpkg
for GDAL, GEOS, and GoogleTest. Pull requests built and tested Debug and
full-driver Release for x64. Pushes to `main` also covered Win32.

## MapWinGIS 5 reference

The legacy map control is `CMapView`, derived from `COleControl`. Its control
class handles `OnDraw` and `OnSize`; drawing code redraws map layers into
GDI+ bitmaps and invalidates the control. Its type library defines the
`_DMap` dispatch interface (version 5.4) and `_DMapEvents`, with published
dispatch IDs and event IDs. Those names, IDs, and observable behaviors are
compatibility references; the GDI+/buffering implementation is not a
requirement for the new renderer.

These observations can be checked against the MapWinGIS 5 source at commit
[`c08894b`](https://github.com/MapWindow/MapWinGIS/tree/c08894b481fdc3c0184de1e29a12f45701f62e02):
the [`CMapView` declaration](https://github.com/MapWindow/MapWinGIS/blob/c08894b481fdc3c0184de1e29a12f45701f62e02/src/MapControl/Map.h#L44-L77),
the [drawing implementation](https://github.com/MapWindow/MapWinGIS/blob/c08894b481fdc3c0184de1e29a12f45701f62e02/src/MapControl/Map_Drawing.cpp#L23),
the [`_DMap` and `_DMapEvents` type-library definitions](https://github.com/MapWindow/MapWinGIS/blob/c08894b481fdc3c0184de1e29a12f45701f62e02/src/MapWinGIS.idl#L6779-L7253),
and the [legacy project settings](https://github.com/MapWindow/MapWinGIS/blob/c08894b481fdc3c0184de1e29a12f45701f62e02/src/MapWinGIS.vcxproj#L38-L39).

The legacy `.vcxproj` declares `UseOfMfc` and `UseOfAtl` as false even though
the control derives from `COleControl`. Do not copy its project settings
without reconciling that configuration against the chosen modern COM
implementation.

## Gaps and implementation path at Phase 0

The first map-rendering slice can reuse `VectorDataset`, `VectorLayer`, GDAL
initialization, and the generated vector fixtures. It still needs a map model
or equivalent layer state, a way to provide geometry coordinates to a
renderer, a backend-independent rendering boundary, and a hostable ActiveX
project with a repeatable activation test.

The smallest sequence is to define component boundaries and compatibility
scope; add COM activation; establish paint, resize, and cleanup; expose the
geometry needed by a CPU renderer and display a real vector layer; then add
OpenGL and capability selection, strengthen fallback and resource policies,
validate platforms and hosts, and document the implementation.

The CPU-first vertical slice is complete when a repeatable test activates the
control in a supported host, resize/repaint/cleanup behavior is covered, and a
rendering test draws a real vector fixture. Complete these checks before
starting OpenGL work.

The implemented result kept COM outside Core, used static ATL for the control,
and introduced replaceable GDI and OpenGL backends. The current automation
surface, map state, supported geometry, and validation paths are documented in
[ARCHITECTURE.md](ARCHITECTURE.md).
