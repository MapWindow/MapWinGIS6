# ActiveX Test Host

ActiveX Test Host is a Windows Forms application for testing the MapWinGIS ActiveX control. It loads vector datasets and lets you test layers, map navigation, and rendering.

## Build

Run these commands from the repository root:

```powershell
pwsh -File build\scripts\bootstrap-vcpkg.ps1
msbuild MapWinGIS6.slnx -restore -p:Configuration=Debug -p:Platform=x64 -m
```

The solution builds the host beside the ActiveX control and its native dependencies. For x86, build the matching `Win32` platform.

## Run

Start the manual host from an interactive Windows desktop session:

```powershell
pwsh -File samples\CSharp\ActiveXTestHost\Run-ActiveXTestHost.ps1 -Configuration Debug -Platform x64
```

The host activates the control through its application manifest. It does not require global COM registration.

## Load and manage layers

The host references the reusable `MapWinGIS.Controls` project and docks its
`LayerControl` on the left. The control is bound to the hosted OCX and reads
the map's public `IMapWinGISControl7` contract. The host does not populate a
second layer list.

Select `Open` to choose one or more vector datasets. You can also drag files
onto the host. Each dataset contributes its first layer. The layer control
shows names, feature counts, stable IDs, geometry icons, visibility check
boxes, and source paths. Select a layer and choose `Layer` to fit it, or use
the context menu to zoom, rename, reorder, or remove it. Choose `Map` to fit
all layers and `Clear` to remove all layers.

Available file formats depend on the GDAL drivers in the build. The host does not display raster datasets.

Before an interactive load, the host probes the dataset projection. If the map
has another projection, a dialog offers three choices:

1. Reproject the layer to the map projection for display.
2. Load the layer in its source coordinates.
3. Cancel the load.

The dialog belongs to the host. The ActiveX control only exposes projection
facts and display operations.

## Test navigation

Choose `Zoom +` or `Zoom -` to change the map scale immediately. Select `Pan`, `Zoom In`, or `Zoom Out` to choose what a map click does. Use the arrow buttons to pan by the `Pan units` value.

In `Pan` mode, drag with the left mouse button to pan. In `Zoom In` mode, click the map to zoom in and center on that point; in `Zoom Out` mode, click to zoom out around that point. To zoom to a rectangle, hold `Shift` while dragging in `Pan` mode, or drag in `Zoom In` mode. Hold `Space` while dragging to pan temporarily. Ctrl-click keeps its existing Zoom Out override. The mouse wheel zooms at the cursor.

Choose `Backend` to cycle the rendering preference through Automatic, GDI,
and OpenGL. Choose `Repaint` to request a redraw. Choose `Recreate` to dispose
of the control and create it again.

## Debug a map

The `Debug log` panel records host actions, map-projection probes, dataset
load results, navigation requests, tile eligibility, selected tile zoom,
cache hits, HTTP requests, OpenStreetMap tile URLs, response status codes,
and tile failures. Messages are timestamped and drained from the control's
thread-safe native diagnostic queue every 250 ms.

Use `Clear` to empty the panel and the pending native messages. Use `Copy all`
to copy the current log to the clipboard for an issue report. The panel keeps
a bounded amount of recent text so a long interactive session cannot grow the
window indefinitely.

## Test rendering backends

The status bar shows the active rendering backend and rendering status. Automated mode selects GDI, then requests OpenGL. The OpenGL request can fall back to GDI when the scene or system does not support OpenGL.
Automated vector-rendering checks hide the background tile layer so network
tile responses cannot change the sampled pixels.

With the default `Automatic` preference, Fill frames are painted with GDI
until OpenGL fill meshes exist. The control prepares those meshes with
bounded background workers from an immutable scene snapshot. The control
publishes them only from its owner-thread completion handler, and only after
the first frame of a newly loaded or changed layer set has been presented, so
that frame is never delayed by mesh publication or OpenGL warm-up. After
publication, the control warms the OpenGL target and invalidates the layer
frame; a later frame switches to OpenGL. `RenderingStatus` reports GDI while
the meshes are pending and OpenGL after the transition succeeds.

## Read the load and first-frame timings

Interactive Open and drag-and-drop loads use
`BeginLoadVectorDataset` and completion events, so the scene read does not
block the UI thread. The rightmost status-bar field shows the async load
duration up to the completion event and how long the first repaint took. The
host measures that repaint synchronously inside the completion event, before
any other queued paint can run. Use it for a debugger-free comparison with
MapWinGIS 5; meaningful timings require a Release build.

## Run automated checks

Run automated mode from an interactive Windows desktop session:

```powershell
pwsh -File samples\CSharp\ActiveXTestHost\Run-ActiveXTestHost.ps1 -Configuration Debug -Platform x64 -Automated
```

The host writes individual results to
`bin\Debug\x64\ActiveXTestHost-results.json`. It generates Point, MultiPoint,
polyline, multipart polyline, and polygon Shapefiles, including a null Point
record. It loads each family separately, verifies pixels with GDI and a
requested OpenGL backend, then loads all families together and exercises
navigation, resizing, clearing, recreation, stable IDs, and invalid inputs.
The results also include threshold-free load, first-frame, steady-frame, pan,
zoom, and private-memory measurements for small (4-feature), medium
(1,000-feature), and large (10,000-feature) point datasets. Automated mode does
not open the projection mismatch dialog. A watchdog stops the run after 30
seconds. Use `-TimeoutSeconds` to set a value from 5 to 300 seconds.

## Limitations

The host loads only the first layer from each dataset. Reprojection changes
display coordinates only. It does not edit the source data. The host does not
implement raster display, vector editing, or tile services. Automated checks
require Windows and an interactive desktop session. An OpenGL request can fall
back to GDI when the requested backend cannot draw the scene.
