# Testing

- Framework: GoogleTest from the vcpkg `tests` feature (enabled by default
  through the MSBuild `MwgVcpkgFeatures` setting and when `MWG_BUILD_TESTS` is
  on for CMake).
- Core test project: `tests/MapWinGIS.Core.Tests`, built with the solution or
  CMake.
- First-call GDAL initialization test project:
  `MapWinGIS.Core.GdalInitialization.Tests` in `tests/MapWinGIS.Core.Tests`,
  built with the solution or CMake. It runs in its own process because GDAL's error
  handler and data paths are process-wide and `GdalEnvironment` initializes
  only once.
- ActiveX test project: `tests/MapWinGIS.ActiveX.Tests`, built with the solution
  or CMake when `MWG_BUILD_ACTIVEX` is enabled.
- Managed WinForms control tests:
  `tests/MapWinGIS.Controls.Tests`, built with the solution or CMake when the
  .NET SDK and ActiveX target are available. The project uses MSTest on
  `net10.0-windows`; COM behavior is exercised through the internal
  `ILayerMapAdapter` seam so tests do not require OCX registration.
- CMake registers the Core tests independently of ActiveX. It adds the
  ActiveX-specific suite only when ActiveX is enabled.
- ActiveX implementation sources used by tests are compiled into the test
  executable with `MWG_ENABLE_RENDERER_TEST_HOOKS`; MSBuild builds those units
  in `MapWinGIS.ActiveX.Impl.lib`.
- Shared fixtures and helpers live in `TestData.h/.cpp` (`TempDirectory`,
  `MakeSampleShapefile`, `MakeProvincesDataset`, `MakeRectanglesDataset`, and
  layer constants). Extend these instead of writing per-file fixture code.
  `MakeRectanglesDataset` writes one rectangle per given extent, so map tests
  can place layers at chosen coordinates or create an empty layer.

## Running the legacy MSBuild tests

Run the MSBuild test executables from the repository root:

```powershell
bin\Debug\x64\MapWinGIS.Core.Tests.exe
bin\Debug\x64\MapWinGIS.Core.GdalInitialization.Tests.exe
bin\Debug\x64\MapWinGIS.ActiveX.Tests.exe
bin\Release\x64\MapWinGIS.Core.Tests.exe --gtest_output=xml:testresults.xml   # CI
bin\Release\x64\MapWinGIS.Core.GdalInitialization.Tests.exe --gtest_output=xml:gdal-initialization-testresults.xml
bin\Release\x64\MapWinGIS.ActiveX.Tests.exe --gtest_output=xml:activex-testresults.xml
```

Also runnable from Visual Studio Test Explorer (GoogleTest adapter picks it
up automatically).

### CMake and CTest

CTest discovers individual cases from all enabled native test suites. Core
tests remain available when `MWG_BUILD_ACTIVEX` is disabled:

```powershell
cmake --preset x64-debug
cmake --build --preset x64-debug
ctest --preset x64-debug
```

`gtest_discover_tests()` registers individual cases for CTest. Tests run from
the build's runtime directory, which contains their dependent DLLs and
GDAL/PROJ data. When ActiveX is enabled, this directory also contains the OCX.
GoogleTest writes per-test XML files under `test-results` in the build
directory. The `x64-debug` test preset shows output on failure and excludes
tests labelled `interactive`, including the registration-based activation
check. CTest can also write a single JUnit report:

```powershell
ctest --test-dir out\b\x64d --output-on-failure -LE interactive `
    --output-junit out\b\x64d\ctest.xml
```

To run one case from CTest, match its fully qualified GoogleTest name:

```powershell
ctest --test-dir out\b\x64d -R 'VectorDatasetTest.ReportsTheDriverAndPath' --output-on-failure
```

### CMake and CLion

Use the imported `CMakePresets.json` profile for the desired
architecture/configuration. CMake registers individual GoogleTest cases for
IDE discovery; CLion's GoogleTest integration can display them after reload.
Run or debug a test from the test tree, and use the GoogleTest filter field to
run a subset. The executable and its runtime dependencies are colocated, so
CLion can launch it directly without a CTest environment setting.

From the command line, CTest can run a GoogleTest filter by selecting matching
registered test names with `-R`. To pass a GoogleTest filter directly to the
test executable, run it from its CMake runtime directory:

```powershell
Push-Location out\b\x64d\bin
.\MapWinGIS.Core.Tests.exe '--gtest_filter=VectorDatasetTest.*'
Pop-Location
```

## ActiveX host integration checks

### Registered native control check

The native verification script registers the control for the current user,
creates it through its ProgID, checks the automation boundary, and runs the
registered-control hosting test. It checks both per-user registry views first
and refuses to run if the control's CLSID or either ProgID is already
registered. Run it from a PowerShell process that matches the target
architecture:

```powershell
pwsh -File tests\MapWinGIS.ActiveX.Tests\Verify-ActiveXActivation.ps1 -Configuration Debug -Platform x64
```

The native script requires `MapWinGIS.ActiveX.Tests.exe` and its
`ActiveXHosting.ResizesRepaintsAndRecreatesControl` test. Both CMake and
MSBuild build this executable when ActiveX is enabled. CMake's
`Verify-ActiveXActivation` CTest entry runs the script against the
ActiveX-specific executable and is labeled `interactive`.

## Build configuration tests

```powershell
pwsh -File build\scripts\Test-BuildConfiguration.ps1
```

These tests pass `tests%3Bfull-drivers` on the MSBuild command line in a path
with spaces and inspect the resulting dependency arguments.
They also make sure that only Core deploys GDAL and PROJ data to the shared
output folder. CI runs them before the solution build. Builds with
`full-drivers` also test the release driver set in `GdalEnvironment` tests.
Pull requests run both Debug and full-driver Release tests for x64.

The native `MapWinGIS.ActiveX.Tests` project covers COM activation, rendering
through GDI and OpenGL, GDAL progress/completion events, and asynchronous
vector loads, including cancellation, failure details, and control destruction.
Class-factory tests require no COM registration. They inspect the native
control through test-only friend helpers, without changing its COM interfaces.
They cover whole-pixel cached pan draws, fractional and oversized offsets,
failed-resize cache invalidation and redraw notifications, and screen-buffer
preservation across scaled draws.
Renderer tests cover BGRA color and row order, temporary staging buffers,
reused GPU geometry buffers across pan, zoom, and render-mode changes, and
context-initialization retry delays and resize-triggered retries.
Diagnostic conversion tests verify that malformed UTF-8 and embedded NULs
are replaced instead of rejecting a completed operation's result.
Its registered-control host test also sends a wheel zoom and captured drag to
the hosted control and verifies their viewport effects. The nested retry-timer
check uses the dispatch window owned by that control, not a process-wide class
lookup. Run this opt-in test with
`tests\MapWinGIS.ActiveX.Tests\Verify-ActiveXActivation.ps1`.

### C# ActiveX test host

The .NET 10 WinForms host exercises the real ActiveX control through `AxHost`
using registration-free COM activation from its embedded application
manifest. It has a visible manual mode and an `--automated` mode that uses the
same host, resize, repaint, and dispose paths, with no COM registry changes.
The automated checks also run a GDAL raster conversion and check progress and
completion events, including operation IDs and progress arguments.
The sample references `MapWinGIS.Controls` and binds one `LayerControl` to the
hosted OCX; layer synchronization is exercised through the real COM connection
instead of a manually populated sample list.

In manual mode, use `Open` or drag files onto the host to add vector
datasets. The layer control shows names, feature counts, stable IDs, visibility,
style-derived geometry icons, and source paths. Its context menu supports zoom,
rename, reorder, and remove. Each dataset contributes only its first layer.
The file formats available depend on the GDAL build.

Use `Clear` to remove all layers, `Zoom +` and `Zoom -` to change zoom,
`Map` to fit all layers, and `Layer` to fit the selected layer.
The arrow buttons pan by the `Pan units` value in dataset coordinates.
The status strip shows core initialization, layer and feature totals,
the rendering backend, and rendering status or operation errors.
`Backend` cycles the rendering preference through Automatic, GDI, and OpenGL.
`Recreate` restores the startup layer, and `Repaint` requests a redraw.

From an interactive Windows desktop session, run:

```powershell
pwsh -File samples\CSharp\ActiveXTestHost\Run-ActiveXTestHost.ps1 -Configuration Debug -Platform x64 -Automated -TimeoutSeconds 120
```

The launcher makes no COM registration changes. Automated mode creates a
visible window and runs the UI message loop. It generates Point, MultiPoint,
polyline, multipart polyline, and polygon Shapefiles; the Point dataset also
contains a null record. It checks the `CoreInitialized` automation property,
loads each geometry family separately, and samples its rendered color pixels
for GDI and a requested OpenGL path. It then loads all five families together
and verifies mixed rendering, stable IDs, feature counts, navigation, and
two-way layer-control synchronization. The automation harness drives control
visibility, rename, reorder, and remove commands, then verifies the same map
changes through the public API and confirms later API changes refresh the
control. Automated vector checks hide background tiles so network responses do
not affect pixel assertions. The
OpenGL request can use GDI when OpenGL is unavailable or the scene is
unsupported. The host recreates the control and reloads the polygon layer. It
calls the original `LoadVectorDataset` method and reads `LayerLoaded` and the
absolute `FeatureCount` on each fresh control.

The run also checks failed dataset loads, per-layer and map fitting, zoom in
and out, pan, cursor-anchored zoom, navigation after resizing, invalid layer
IDs, and navigation with no layers. It clears and reloads layers and makes
sure failed loads and navigation do not change layer or feature counts. The
report records threshold-free load, first-frame, steady-frame, pan, zoom, and
process-memory measurements for point datasets containing 4, 1,000, and
10,000 features. The host writes individual outcomes to
`bin\Debug\x64\ActiveXTestHost-results.json`. Pixels are sampled from the host
window's own composed content (`PrintWindow` with `PW_RENDERFULLCONTENT`), not
from the screen, so another window on top or a lost foreground race does not
affect pixel checks. The input check sends Space down and up, drags while Space
is held, and clicks in the selected ZoomOut mode. It checks the visible ZoomOut,
Pan, and pan-drag cursors, then compares map pixel positions and counts after
pan and zoom. This check requires the host to become the foreground window. If
the host does not activate itself, activate it during the foreground wait. The
wait lasts at most 45 seconds and leaves 20 seconds for startup and cleanup
within the configured timeout. If the desktop does not grant foreground
activation or child-control focus, the host records the input check as skipped
with `Passed` false and `Skipped` true. The overall run can still exit
successfully, and its final status reports the skipped count. A watchdog
enforces a 30-second default timeout; `-TimeoutSeconds` changes it from 5 to
300 seconds. The first
run after a fresh build can be slow while the new native DLLs load (one Win32
run exceeded 30 seconds); rerun it before treating a timeout as a hang. These
integration checks require Windows and an interactive desktop session; the
input check also requires foreground-window access. They are not currently
part of CI.

The host executable accepts `--automated`, `--results <path>`, and
`--timeout-seconds <5-300>`. The PowerShell launcher supplies these options
and starts the host without changing COM registration.
For CMake output, the C# launcher accepts `-BinDirectory out\b\x64d\bin`;
this override applies to the C# host and does not change the native
verification script's test executable.
For build and manual-use instructions, see the
[ActiveX Test Host README](../samples/CSharp/ActiveXTestHost/README.md).

## Rendering performance baseline

The `RenderingBaseline` tests are opt-in. They use either a generated
GeoPackage grid of convex 32-vertex polygons or the dataset named by
`MWG_RENDERING_BASELINE_DATASET`. `MeasuresTriangulationDisabledCosts` builds a
mesh-free scene (configuration A for GDI, which still fills the original rings,
and configuration C for OpenGL outline-only rendering).
`MeasuresCoreSceneAndBackendCosts` explicitly requests fill-mesh preparation
(configurations B and D). Successful backends report first and steady frame
times, plus pan and zoom frames, for a 1280x720 off-screen target. Normal scene
creation does not perform triangulation. When the OpenGL backend draws a
source-only fill scene (the explicit `OpenGL` preference), it lazily
triangulates on that draw and reuses those backend-owned meshes on later
draws. With the default `Automatic` preference the coordinator instead paints a
mesh-pending Fill frame with GDI. Missing meshes are prepared from immutable
scenes on bounded background workers, then published to the control thread.
The owner-thread publication warms the OpenGL context, staging buffer, and
framebuffer for the current viewport before invalidating the frame. If the
completion arrives before the first frame of a new layer set, publication and
warm-up wait until that GDI frame has been presented. The next
frame selects OpenGL once every layer is ready without allocating the target
inside that paint.
`MeasuresLazyOpenGlFillCosts` measures
that production path separately and verifies that scene preparation creates no
meshes and later steady, pan, and zoom draws do not triangulate again. The
renderer regression suite also checks lazy triangulation of concave and holed
polygons across outline/fill changes, viewport changes, cache invalidation, and
scene removal. It covers pending, ready, failed, cancelled, and replaced-scene
background states, and asserts that a mesh-pending Automatic frame reports
GDI as the active backend and a later frame switches back to OpenGL once
meshes are published. Polyline datasets are covered through GDI, OpenGL,
multipart separation, clipping, GPU-buffer reuse, and ActiveX loading. Point
datasets are covered through single and multipart scene data, styling,
visibility, clipping, GPU-buffer reuse, and ActiveX loading. OpenGL pixel
and buffer-lifecycle tests that require a framebuffer-capable context are
conditional on that capability. GitHub-hosted Windows CI can skip those tests,
so run them locally on an FBO-capable OpenGL driver to verify that coverage.

`MeasuresEndToEndFirstFrameThroughTheControl` and
`MeasuresEndToEndAsyncLoadFirstFrameThroughTheControl` close the measurement
gap between the isolated renderer baselines and the user-visible load path.
They host the control through its class factory (no registry registration),
load `MWG_RENDERING_BASELINE_DATASET` through `LoadVectorDatasetEx` or
`BeginLoadVectorDataset`/`EndLoadVectorDataset`, and force the first `OnDraw`
into a 1280x720 memory DC with the default `Automatic` settings. They report
the load time, the first presented frame time, the active backend, and the
diagnostic breakdown. The active backend may be GDI while preparation is
pending or OpenGL when publication completes before the draw. Without timing
thresholds, they assert that the first frame presents filled pixels without a
triangulation failure.

Performance diagnostics are disabled by default and aggregate process-wide
timings with `std::chrono::steady_clock`. The collector records dataset
opening, layer metadata, OGR feature reads, internal geometry conversion,
scene construction, GEOS validation, triangulation, OpenGL geometry
submission, complete backend rendering, and `glReadPixels`. It also records
feature/geometry counts, triangles, invalid and failed triangulations,
viewport skips, and scene-cache hits and misses. OpenGL records the build and
upload of layer GPU buffers in their own scope, separate from draw
submission. The complete-frame scope covers rendering, readback, and
presentation; context recovery, WGL context and framebuffer creation, and
the staging allocation are recorded in the OpenGL context-initialization
scope, and mesh preparation (triangulation) is recorded separately — none
of these is part of the frame scope, so the breakdown does not
double-count them. On systems
with OpenGL 1.5 or the ARB buffer-object extension, unchanged source geometry
is uploaded once; other systems retain the client-array fallback.

`RenderingBaseline.MeasuresComplexPolygonCosts` generates a second dataset —
concave L-shaped polygons, holed rectangles where every feature is a
two-component multipolygon, and concave 32-vertex star polygons across three
layers — and additionally reports the number of triangulated polygons and the
mesh storage (vertices plus indices). Its scene preparation explicitly
requests one-time fill-mesh preparation for every polygon. Earcut is the fast
path; GEOS constrained Delaunay triangulation remains the fallback.
Results are recorded as GoogleTest properties; the tests fail only when a
stage fails. Use a Release build for meaningful numbers:

```powershell
$env:MWG_RUN_RENDERING_BASELINE = '1'
$env:MWG_RENDERING_BASELINE_FEATURES = '100000'   # optional; default 50000
$env:MWG_RENDERING_BASELINE_DATASET = 'C:\data\large-polygons.shp' # optional
bin\Release\x64\MapWinGIS.ActiveX.Tests.exe --gtest_filter=RenderingBaseline.*
```

When `MWG_RENDERING_BASELINE_DATASET` is set, the first two tests run both the
fill-enabled and outline-only configurations against that same source. The
complex-geometry test continues to generate its own controlled dataset. The
original 10.3 MB, 2,459-feature shapefile referenced by the performance plan
is not committed to the repository; set the variable to rerun that exact
baseline.

Phase 1 measurements on one developer workstation (Release, hardware OpenGL)
used a generated 2,459-feature grid with 32 vertices per polygon:

| Configuration | Scene preparation | First frame | Steady frame | Pan / zoom |
|---|---:|---:|---:|---:|
| A. GDI, no fill meshes | 7.7 ms | 7.2 ms | 6.3 ms | 6.1 / 5.4 ms |
| B. GDI, fill meshes | 230.6 ms | 7.4 ms | 6.2 ms | 6.1 / 5.6 ms |
| C. OpenGL, no fill meshes | 7.7 ms | 0.0 ms rejection | — | — |
| D. OpenGL, fill meshes | 230.6 ms | 220.8 ms | 2.8 ms | 2.8 / 2.5 ms |

In configuration D, GEOS validation took 13.4 ms and triangulation 205.8 ms,
so triangulation accounted for about 89% of scene construction. The scene
contained 73,770 triangles. With triangulation disabled, OGR feature reads
took 5.0 ms and internal geometry conversion took 1.8 ms of the 7.7 ms scene
build. The first OpenGL frame included 220.8 ms of context and target setup;
subsequent frames took about 2.8 ms. Across eight OpenGL draws,
`glReadPixels` took 20.0 ms in aggregate, while transformed client-array
submission took 5.3 ms. These measurements show scene triangulation is the
dominant opening cost on the generated grid, without assuming it is the only
cost for other datasets.

Configuration C records the Phase 1 rejection because that baseline predates
the mesh-free OpenGL outline mode. The baseline test now exercises that
outline mode directly when OpenGL is available. Viewport culling and its
skipped-feature counter remain zero because scene construction currently
processes all features.

Previous measurements on one developer workstation, with triangulation
included in scene preparation, remain useful as history:

| Measurement | Convex grid, 50k polygons | Complex mix, 162.5k meshes |
|---|---:|---:|
| Core open dataset | 1.8 ms | 2.1 ms |
| Core prepare render scene | 2,505.6 ms | 2,758.7 ms |
| Mesh storage (vertices+indices) | — | 32.1 MiB |
| Private memory increase for scene | 87.6 MiB | 86.4 MiB |
| GDI frame (median) | 84.0 ms | 163.9 ms |
| OpenGL first frame | 291.4 ms | 49.3 ms |
| OpenGL frame (median) | 28.4 ms | 38.1 ms |
| Private memory increase total | 203.7 MiB | 94.4 MiB |

The complex mix is 50k concave L-shapes, 50k holed multipart features, and
12.5k star polygons (162,500 triangulated meshes in total); it ran after the
convex grid in the same process, so its total memory does not repeat the
one-time OpenGL driver allocation. Triangulation runs once per polygon during
scene preparation and the meshes are reused on redraw, so the triangulation
cost shows up in scene preparation, not in per-frame times. Before
triangulation existed, the same convex grid prepared its scene in 91.5 ms per
100k features; triangulation now dominates scene preparation at roughly
15 µs per polygon on this workstation. OpenGL frames re-submit all geometry
because there is no unchanged-geometry cache.

The pre-triangulation measurements are retained for comparison:

| Measurement | x64, 10k (previous) | x64, 100k (previous) | x64, 100k (sequential) |
|---|---:|---:|---:|
| Core open dataset | 1.5 ms | 1.5 ms | 1.5 ms |
| Core prepare render scene | 717 ms | 15,225 ms | 91.5 ms |
| Private memory for the scene | 8.5 MiB | 62.8 MiB | 61.5 MiB |
| GDI frame (median) | 17.5 ms | 308 ms | 171.4 ms |
| OpenGL first frame | 157 ms | 350 ms | 233.7 ms |
| OpenGL frame (median) | 10.0 ms | 82.3 ms | 80.5 ms |
| Private memory, total | 91.7 MiB | 167.4 MiB | 167.2 MiB |

Phase 6 was measured again on the same developer workstation against the
`development` commit immediately before this phase, using a Release build and
the generated 2,459-feature grid:

| OpenGL measurement | Before | Phase 6 |
|---|---:|---:|
| First frame (context + draw) | 158.8 ms | 161.3 ms |
| Steady frame (median) | 2.7 ms | 2.5 ms |
| Pan | 2.6 ms | 2.3 ms |
| Zoom | 2.6 ms | 2.3 ms |
| Eight framebuffer readbacks | 18.3 ms | 13.5 ms |

The first-frame timings are noise-sensitive and include one-time context and
buffer setup. The Phase 6 geometry-submission scope covers the initial GPU
upload plus eight draws, so it is not directly comparable with the old
per-frame transformed client-array submission total. The frame still requires
`glReadPixels` because the control presents through GDI; this phase removes the
extra CPU scanline reversal, not the required GPU-to-CPU transfer.

Phase 7 validated the production lazy-fill path on one Release x64 run with the
same generated 2,459-feature grid. Source-only scene preparation took 3.0 ms
instead of 225.7 ms for explicit fill-mesh preparation. The lazy OpenGL first
fill took 367.5 ms, and steady, pan, and zoom frames took 3.3, 3.2, and 3.1 ms.
The explicit-mesh run measured 3.1, 3.3, and 3.0 ms for those repeated
operations, so the retained lazy meshes remained within normal run-to-run
variation while 2,459 polygons triangulated exactly once. This measurement is
diagnostic rather than a CI timing threshold.

First-frame plan Phase 1 (2026-11-25) validated the user-visible path
end-to-end on one developer workstation against the real 10.3 MB, 2,459-feature
shapefile (`MWG_RENDERING_BASELINE_DATASET`), 1280x720 target, default
`Automatic` settings, both load entry points. Every first frame reported GDI
as the active backend and performed zero triangulations:

| Measurement | Release | Debug |
|---|---:|---:|
| `LoadVectorDatasetEx` → first presented frame | 182 + 31 = 213 ms | 1073 + 91 = 1164 ms |
| `Begin/EndLoadVectorDataset` → first presented frame | 166 + 32 = 198 ms | 1071 + 91 = 1162 ms |

Comparisons with MapWinGIS 5 must use Release builds: the same workstation
spent 1,797 ms in the OpenGL lazy-fill first frame before the first-frame plan
(triangulation 1,689 ms of it; GPU buffer build+upload 28 ms; frame render
88 ms excluding triangulation; eight `glReadPixels` calls 36 ms total), and
Debug builds of GDAL/GEOS inflate triangulation roughly six-fold. The scene
read dominates the remaining load time (about 165 ms Release / one second
Debug for the 2,459 features); Phase 3 moved this read to the host's async
entry point rather than replacing the driver's sequential read semantics.

Phase 2 (2026-11-25) replaced the normal fill-mesh path with earcut.hpp and
added bounded parallel background preparation for the ActiveX control. On the
same Release x64 workstation and real dataset, the `MeasuresLazyOpenGlFillCosts`
test completed all 2,470 polygon meshes in a 93.8 ms first OpenGL fill frame;
the process-wide triangulation timer summed 178.9 ms across the four
workers. Triangles generated changed from 586,414 to 585,661 because earcut
does not add the GEOS triangulation's redundant interior topology, while the
existing hole, concavity, multipart, touching-ring, and pixel tests stayed
green. The default load-to-first-GDI-frame run measured 102.5 ms load plus
20.3 ms first paint; the async entry point measured 118.9 ms plus 21.2 ms.
Those values are diagnostic single runs, not timing thresholds.

Phase 3 moved the remaining user-visible setup off the OpenGL transition.
The ActiveX control now warms its context and framebuffer while publishing
completed background meshes, and the C# test host's interactive Open and drag
paths use `BeginLoadVectorDataset` and `GdalOperationCompleted` instead of
blocking on `LoadVectorDatasetEx`. The host reports the asynchronous load
duration up to the completion event and measures the first repaint inside that
event, so a later cached blit cannot be reported as the first frame.
On 2026-11-26, the real-dataset Release run measured 93.4 ms load plus 21.6 ms
first paint for `LoadVectorDatasetEx`, and 194.4 ms load plus 20.4 ms first
paint for `BeginLoadVectorDataset`/`EndLoadVectorDataset`. Both runs reported
GDI for the first frame and stayed below the 250 ms end-to-end target.

The Phase 3 measurements did not justify changing geometry semantics. Release
load and first paint were already within the 250 ms end-to-end target, and
steady pan and zoom were 2-3 ms. Display-resolution vertex reduction remains
deferred because it would add viewport-dependent CPU caches or repeated
transform work to the reusable immutable scene. OGR Arrow/batch reading also
remains deferred: the existing sequential scene read is about 80-165 ms on
the recorded Release runs, so a driver-specific alternative needs a benchmark
that demonstrates a meaningful win without weakening read-error detection or
the current GDAL abstraction.

Scene preparation reads geometries sequentially through OGR and copies
their coordinates directly, avoiding indexed lookups, WKT serialization, and
reparsing. The 100k-feature measurement dropped from 15,225 ms to 91.5 ms on
the recorded x64 run before triangulation was added. Total memory includes
the OpenGL driver and context.

## Conventions

- One test file per area under test (`VectorDatasetTests.cpp`,
  `VectorLayerTests.cpp`, `VectorRenderSceneTests.cpp`,
  `GdalEnvironmentTests.cpp`).
- Fixture classes go in an anonymous namespace and derive from `testing::Test`
  or `testing::TestWithParam<T>` for parameterized cases. Use `protected:`
  `SetUp()` and production member naming (`_camelCase`).
- Test names are PascalCase behavior statements:
  `ReportsTheDriverAndPath`, `RejectsOutOfRangeFieldIndexes`. Use `TEST_F`
  with fixtures, `TEST_P` with parameterized fixtures, and plain `TEST` for
  one-off cases. Register parameter values with `INSTANTIATE_TEST_SUITE_P`.
- Prefer `EXPECT_*`; use `ASSERT_*` only when continuing would crash (e.g.
  before dereferencing).
- Cast `[[nodiscard]]` returns to `(void)` inside `EXPECT_THROW`.
- Append `<< value` to expectations on strings when the failure output
  matters.
- Test files carry the same SPDX and Doxygen header as production files.
- `ViewTransform` tests check that the renderers' transform gives the same
  screen positions as `Viewport::MapToScreen` and requires a valid viewport.
- Multi-layer rendering is tested in three places, none of which needs a
  window or ActiveX: `MapRenderSceneTests.cpp` covers scene order, hidden and
  empty layers, and per-layer failures; `MapViewTests.cpp` covers fitting,
  resizing, and scene invalidation; and `VectorLayerRendererTests.cpp` draws
  layers with different extents into memory bitmaps and samples the pixels at
  `Viewport::MapToScreen` positions, for GDI and, when available, OpenGL.
- Map view tests count source reads across visibility changes, lazy preparation,
  layer removal, clearing, and selective invalidation. They also cover retrying
  a failed layer without rebuilding other layers and retaining transferred
  scene storage when another prepared layer is added.
- Scene tests cover both extent paths, ignored attributes, and restoring
  attribute reads after a traversal failure. Slow extent calculation also
  seeds the vector layer cache, so later extent queries need no scan.
  Flat-buffer tests cover multipart and interior-ring ranges, rejected
  offsets, and independent coordinate storage after copying and moving.
  Existing renderer pixel assertions cover the same shapes with flat buffers.
  A copied-scene case compares every pixel after releasing the original
  coordinate buffers, for GDI and for OpenGL when available.
- Native `ActiveXMapTest` cases activate the real OCX through its class factory
  without registration. They cover stacked loads, rejected loads, cached
  feature totals, dataset release through `ClearLayers`, `WM_SIZE`, and draws
  into alternate-sized targets that must not change the live fitting size.
- `VectorReadTestDriver` simulates unknown feature counts and read failures.
  Its features include polygon, null, and empty geometries. Tests cover retrying
  failed ID scans, exact counts, and scene reuse through Core and ActiveX.
  Read counters detect repeated traversal during loading and the first draw.
- Renderer regressions compare edge-adjacent pixels at quarter- and
  three-quarter-pixel rectangle coordinates for GDI and OpenGL. Overlapping
  layers make drawing order visible: the top fill covers the bottom outline.
  Map view tests fit point and zero-span extents, and tiny targets with default
  padding. Map scene tests isolate standard geometry-read exceptions, reuse
  the resulting scene, and let allocation failures propagate.
- `ViewportTests.cpp` covers pan, center-zoom, and anchored-zoom calculations
  and their limits, and
  `MapViewTests.cpp` covers zoom to map and layer, zoom in and out, empty and
  missing-layer cases, and pending-fit handling on `MapView`. Pending-fit
  tests cover replacement in both directions between map and layer fits,
  cancellation by pan and center zoom, and cancellation by missing or empty
  layers. They also cover unchanged navigation at a resolution limit and
  `ZoomAt` on a zero-sized viewport, which keep the pending fit.
  Viewport tests cover anchor movement when the new center raises the
  minimum resolution, and direct zoom-out multiplication without a reciprocal.
  The opt-in registered-control host test also verifies cursor-anchored wheel
  zoom and drag-to-pan pixel scaling and direction.
- Cover for each feature: happy path, empty/missing input, out-of-range
  indexes, null values, non-ASCII paths, write-then-reopen round-trips, and
  error cases.
- Test data is generated at runtime inside a `TempDirectory`; do not commit
  shapefiles or databases to the repository.
- `MakeProvincesDataset` creates Shapefile and GeoPackage fixtures for layer
  tests. Each has four polygons in EPSG:28992, all five field types, null
  values, and UTF-8 names. Tests edit their own generated datasets.
- Wrap expected GDAL noise in `GdalEnvironment::QuietScope`.
- Tests use local generated data and do not require network access by default.
  Set `MWG_RUN_NETWORK_GDAL_TESTS=1` to enable the public `/vsicurl/` COG test.
  Set `MWG_RUN_NETWORK_TILE_TESTS=1` to enable
  `TileManager.DownloadsAndCachesALiveOpenStreetMapTile`. It downloads one
  zoom-0 tile from `tile.openstreetmap.org` with the real WinHTTP client, then
  checks a memory-cache hit and, after reopening the SQLite cache, a disk-cache
  hit without network access. Network tests are opt-in so that offline
  machines, firewalled CI runners, and OpenStreetMap rate limiting or outages
  cannot fail the default run.
