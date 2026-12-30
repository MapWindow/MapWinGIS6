// SPDX-License-Identifier: MPL-2.0

using System.Diagnostics;
using System.Drawing;
using System.Drawing.Imaging;
using System.Runtime.InteropServices;
using System.Text;
using System.Text.Json;
using System.Windows.Forms;
using MapWinGIS.Controls;

namespace MapWinGIS.ActiveXTestHost;

internal sealed class MainForm : Form
{
    private const string ProgId = "MapWinGIS6.Control.6";
    private const int ColorWindow = 5;
    private const int HResultFail = unchecked((int)0x80004005);
    private const int HResultInvalidArgument = unchecked((int)0x80070057);
    private const int HResultDispatchException = unchecked((int)0x80020009);
    private const double ZoomStep = 1.5;
    private const byte VirtualKeySpace = 0x20;
    private const uint KeyEventKeyUp = 0x0002;
    private const uint MouseEventLeftDown = 0x0002;
    private const uint MouseEventLeftUp = 0x0004;
    private const uint CursorShowing = 0x0001;
    private static readonly Color MapFillColor = Color.FromArgb(61, 122, 169);
    private static readonly Color MapOutlineColor = Color.FromArgb(24, 58, 82);

#if MWG_X64
    private const ushort ExpectedMachine = 0x8664;
    private const string ExpectedArchitecture = "x64";
#elif MWG_X86
    private const ushort ExpectedMachine = 0x014c;
    private const string ExpectedArchitecture = "x86";
#else
#error The ActiveX test host must target x86 or x64.
#endif

    private readonly HostOptions _options;
    private readonly Panel _surfacePanel;
    private readonly TextBox _diagnosticLog;
    private readonly LayerControl _layerControl;
    private readonly NumericUpDown _panStep;
    private readonly ToolStripButton _panModeButton;
    private readonly ToolStripButton _zoomInModeButton;
    private readonly ToolStripButton _zoomOutModeButton;
    private readonly ToolStripStatusLabel _coreStatusLabel;
    private readonly ToolStripStatusLabel _layerCountLabel;
    private readonly ToolStripStatusLabel _featureCountLabel;
    private readonly ToolStripStatusLabel _epsgLabel;
    private readonly ToolStripStatusLabel _backendLabel;
    private readonly ToolStripStatusLabel _renderingStatusLabel;
    private readonly ToolStripStatusLabel _timingLabel;
    private double? _lastLoadMilliseconds;
    private double? _firstPaintMilliseconds;
    private bool _awaitingFirstPaint;
    private bool _loadingDatasets;
    private bool _diagnosticInterfaceErrorLogged;
    private readonly System.Windows.Forms.Timer _diagnosticTimer = new()
    {
        Interval = 250
    };
    private readonly List<CheckResult> _results = [];
    private readonly object _resultsLock = new();
    private readonly object _reportLock = new();
    private readonly CancellationTokenSource _watchdogCancellation = new();
    private readonly string _testDatasetDirectory =
        Path.Combine(Path.GetTempPath(), $"MapWinGIS.ActiveXTestHost-{Guid.NewGuid():N}");
    private string TestDatasetPath => Path.Combine(_testDatasetDirectory, "polygons.shp");
    private string PointDatasetPath => Path.Combine(_testDatasetDirectory, "points.shp");
    private string MultiPointDatasetPath => Path.Combine(_testDatasetDirectory, "multipoints.shp");
    private string PolylineDatasetPath => Path.Combine(_testDatasetDirectory, "polylines.shp");
    private string MultipartPolylineDatasetPath =>
        Path.Combine(_testDatasetDirectory, "multipart-polylines.shp");
    private string MediumPointDatasetPath =>
        Path.Combine(_testDatasetDirectory, "medium-points.shp");
    private string LargePointDatasetPath =>
        Path.Combine(_testDatasetDirectory, "large-points.shp");
    private GeometryDataset[] GeometryDatasets =>
    [
        new(PointDatasetPath, "point", 4, HasFill: true),
        new(MultiPointDatasetPath, "multipoint", 1, HasFill: true),
        new(PolylineDatasetPath, "polyline", 2, HasFill: false),
        new(MultipartPolylineDatasetPath, "multipart polyline", 1, HasFill: false),
        new(TestDatasetPath, "polygon", 2, HasFill: true)
    ];
    private string[] GeometryDatasetPaths =>
        GeometryDatasets.Select(dataset => dataset.Path).ToArray();
    private long GeometryFeatureCount =>
        GeometryDatasets.Sum(dataset => dataset.FeatureCount);
    private string TestRasterPath => Path.Combine(_testDatasetDirectory, "sample.asc");
    private string TestRasterOutputPath => Path.Combine(_testDatasetDirectory, "sample.tif");
    private ActiveXHostControl? _host;
    private HostMouseMode _selectedMouseMode = HostMouseMode.Pan;
    private Exception? _reportWriteError;

    public MainForm(HostOptions options)
    {
        _options = options;
        ExitCode = options.Automated ? 1 : 0;
        Text = "MapWinGIS ActiveX Test Host";
        ClientSize = options.Automated
            ? new Size(720, 480)
            : new Size(980, 650);
        MinimumSize = options.Automated
            ? new Size(620, 360)
            : new Size(720, 500);
        StartPosition = FormStartPosition.CenterScreen;
        TopMost = options.Automated;

        var toolbar = new ToolStrip
        {
            Dock = DockStyle.Top,
            GripStyle = ToolStripGripStyle.Hidden,
            ImageScalingSize = new Size(16, 16)
        };
        AddToolButton(toolbar, "Open", OpenVectorDatasets,
            "Open vector datasets. Only the first layer of each dataset is loaded; formats depend on the GDAL build.");
        AddToolButton(toolbar, "Clear", ClearLayers, "Remove all loaded layers.");
        toolbar.Items.Add(new ToolStripSeparator());
        AddToolButton(toolbar, "Zoom +", () => RunNavigation(automation => automation.ZoomIn(ZoomStep)));
        AddToolButton(toolbar, "Zoom -", () => RunNavigation(automation => automation.ZoomOut(ZoomStep)));
        toolbar.Items.Add(new ToolStripSeparator());
        toolbar.Items.Add(new ToolStripLabel("Mouse mode:"));
        _panModeButton = AddMouseModeButton(toolbar, "Pan", HostMouseMode.Pan);
        _zoomInModeButton = AddMouseModeButton(toolbar, "Zoom In", HostMouseMode.ZoomIn);
        _zoomOutModeButton = AddMouseModeButton(toolbar, "Zoom Out", HostMouseMode.ZoomOut);
        toolbar.Items.Add(new ToolStripSeparator());
        AddToolButton(
            toolbar,
            "Map",
            () => RunNavigation(automation => automation.FitToMap()),
            "Zoom to the full map.");
        AddToolButton(toolbar, "Layer", ZoomToSelectedLayer, "Zoom to the selected layer.");
        toolbar.Items.Add(new ToolStripSeparator());
        AddToolButton(toolbar, "←", () => PanMap(-1, 0), "Pan left by the selected map-unit step.");
        AddToolButton(toolbar, "→", () => PanMap(1, 0), "Pan right by the selected map-unit step.");
        AddToolButton(toolbar, "↑", () => PanMap(0, 1), "Pan up by the selected map-unit step.");
        AddToolButton(toolbar, "↓", () => PanMap(0, -1), "Pan down by the selected map-unit step.");
        toolbar.Items.Add(new ToolStripLabel("Pan units:"));
        _panStep = new NumericUpDown
        {
            DecimalPlaces = 2,
            Minimum = 0.01M,
            Maximum = 1_000_000_000M,
            Increment = 0.5M,
            Value = 1M,
            Width = 72,
            ThousandsSeparator = true
        };
        toolbar.Items.Add(new ToolStripControlHost(_panStep)
        {
            AutoSize = false,
            Width = 78,
            ToolTipText = "Pan step in the dataset's map-coordinate units."
        });
        toolbar.Items.Add(new ToolStripSeparator());
        AddToolButton(toolbar, "Recreate", RecreateManually, "Recreate the ActiveX control.");
        AddToolButton(toolbar, "Repaint", RequestManualRepaint, "Request a repaint of the control.");
        AddToolButton(
            toolbar,
            "Backend",
            CycleRenderingBackend,
            "Cycle the rendering preference through Automatic, GDI, and OpenGL.");
        toolbar.Items.Add(new ToolStripLabel("Shift-drag: zoom")
        {
            ToolTipText = "Hold Shift and drag a rectangle on the map to zoom to that area."
        });

        var layerPanel = new Panel { Dock = DockStyle.Fill };
        _layerControl = new LayerControl
        {
            Dock = DockStyle.Fill
        };
        _layerControl.Error += OnLayerControlError;
        _layerControl.SelectedLayerChanged += (_, _) => RefreshStatus();
        layerPanel.Controls.Add(_layerControl);

        var layout = new SplitContainer
        {
            Size = ClientSize,
            Dock = DockStyle.Fill,
            Orientation = Orientation.Vertical,
            FixedPanel = FixedPanel.Panel1,
            SplitterDistance = 270,
            Panel1MinSize = 250,
            Panel2MinSize = 250
        };
        layout.Panel1.Controls.Add(layerPanel);

        _surfacePanel = new Panel
        {
            Dock = DockStyle.Fill,
            BackColor = Color.Magenta
        };
        var mapAndDiagnostics = new SplitContainer
        {
            Size = ClientSize,
            Dock = DockStyle.Fill,
            Orientation = Orientation.Horizontal,
            FixedPanel = FixedPanel.Panel2,
            SplitterDistance = Math.Max(260, ClientSize.Height - 245),
            Panel1MinSize = 200,
            Panel2MinSize = 150,
            Panel2Collapsed = options.Automated
        };
        mapAndDiagnostics.Panel1.Controls.Add(_surfacePanel);

        var diagnosticsLayout = new TableLayoutPanel
        {
            Dock = DockStyle.Fill,
            ColumnCount = 1,
            RowCount = 2
        };
        diagnosticsLayout.RowStyles.Add(new RowStyle(SizeType.Absolute, 30));
        diagnosticsLayout.RowStyles.Add(new RowStyle(SizeType.Percent, 100));
        var diagnosticsHeader = new FlowLayoutPanel
        {
            Dock = DockStyle.Fill,
            FlowDirection = FlowDirection.LeftToRight,
            WrapContents = false,
            Padding = new Padding(2)
        };
        diagnosticsHeader.Controls.Add(new Label
        {
            Text = "Debug log",
            AutoSize = true,
            Margin = new Padding(2, 6, 8, 2)
        });
        var clearDiagnostics = new Button
        {
            Text = "Clear",
            AutoSize = true
        };
        clearDiagnostics.Click += (_, _) => ClearDiagnostics();
        diagnosticsHeader.Controls.Add(clearDiagnostics);
        var copyDiagnostics = new Button
        {
            Text = "Copy all",
            AutoSize = true
        };
        copyDiagnostics.Click += (_, _) =>
        {
            if (!string.IsNullOrEmpty(_diagnosticLog!.Text))
            {
                Clipboard.SetText(_diagnosticLog!.Text);
                LogHostDiagnostic("Copied the debug log to the clipboard.");
            }
        };
        diagnosticsHeader.Controls.Add(copyDiagnostics);
        _diagnosticLog = new TextBox
        {
            Dock = DockStyle.Fill,
            Multiline = true,
            ReadOnly = true,
            ScrollBars = ScrollBars.Both,
            WordWrap = false,
            Font = new Font("Consolas", 9)
        };
        diagnosticsLayout.Controls.Add(diagnosticsHeader, 0, 0);
        diagnosticsLayout.Controls.Add(_diagnosticLog, 0, 1);
        mapAndDiagnostics.Panel2.Controls.Add(diagnosticsLayout);
        layout.Panel2.Controls.Add(mapAndDiagnostics);

        var statusStrip = new StatusStrip();
        _coreStatusLabel = new ToolStripStatusLabel("Core: starting");
        _layerCountLabel = new ToolStripStatusLabel("Layers: 0");
        _featureCountLabel = new ToolStripStatusLabel("Features: 0");
        _epsgLabel = new ToolStripStatusLabel("EPSG: -");
        _backendLabel = new ToolStripStatusLabel("Backend: unavailable");
        _renderingStatusLabel = new ToolStripStatusLabel("Rendering: starting")
        {
            Spring = true,
            TextAlign = ContentAlignment.MiddleLeft
        };
        _timingLabel = new ToolStripStatusLabel("Last load: - | First frame: -");
        statusStrip.Items.AddRange(
        [
            _coreStatusLabel,
            new ToolStripStatusLabel("|"),
            _layerCountLabel,
            new ToolStripStatusLabel("|"),
            _featureCountLabel,
            new ToolStripStatusLabel("|"),
            _epsgLabel,
            new ToolStripStatusLabel("|"),
            _backendLabel,
            new ToolStripStatusLabel("|"),
            _renderingStatusLabel,
            new ToolStripStatusLabel("|"),
            _timingLabel
        ]);

        Controls.Add(layout);
        Controls.Add(toolbar);
        Controls.Add(statusStrip);
        EnableDatasetDrop(this);
        EnableDatasetDrop(layout);
        EnableDatasetDrop(layerPanel);
        EnableDatasetDrop(_layerControl);
        foreach (Control control in _layerControl.Controls)
        {
            EnableDatasetDrop(control);
        }
        EnableDatasetDrop(_surfacePanel);
        Shown += OnShown;
        _diagnosticTimer.Tick += (_, _) => DrainDiagnostics();
        if (!options.Automated)
        {
            _diagnosticTimer.Start();
        }
        CreateTestDataset();
    }

    public int ExitCode { get; private set; }

    private void OnShown(object? sender, EventArgs eventArgs)
    {
        if (_options.Automated)
        {
            _ = EnforceTimeoutAsync();
            Activate();
            BeginInvoke(new Action(async () => await RunAutomatedAsync()));
            return;
        }

        RecreateManually();
    }

    private void RecreateManually()
    {
        LogHostDiagnostic("Recreating the ActiveX control.");
        try
        {
            VerifyPrerequisites();
            DisposeHostedControl();
            CreateHostedControl();
            LoadTestLayer();
            _host!.Update();
            Application.DoEvents();
            RefreshStatus();
        }
        catch (Exception exception)
        {
            string message = ExplainFailure(exception);
            _renderingStatusLabel.Text = $"Rendering: {message}";
            MessageBox.Show(
                this,
                message,
                "MapWinGIS ActiveX activation failed",
                MessageBoxButtons.OK,
                MessageBoxIcon.Error);
        }
    }

    private void CycleRenderingBackend()
    {
        LogHostDiagnostic("Cycling the rendering backend.");
        try
        {
            dynamic automation = GetAutomation();
            string previousPreference = automation.RenderingBackendPreference;
            automation.RenderingBackendPreference = previousPreference switch
            {
                "Automatic" => "GDI",
                "GDI" => "OpenGL",
                _ => "Automatic"
            };
            RepaintHost();
            RefreshStatus();
        }
        catch (Exception exception)
        {
            if (_options.Automated)
            {
                throw;
            }

            ShowOperationError(exception);
        }
    }

    private void RequestManualRepaint()
    {
        if (_host is null)
        {
            _renderingStatusLabel.Text = "Rendering: the control is not active.";
            return;
        }

        try
        {
            LogHostDiagnostic("Requesting a manual repaint.");
            RepaintHost();
            RefreshStatus();
        }
        catch (Exception exception)
        {
            ShowOperationError(exception);
        }
    }

    private async Task RunAutomatedAsync()
    {
        try
        {
            RecordCheck("Prerequisites", VerifyPrerequisites);
            RecordCheck("Activation and creation", CreateHostedControl);
            RecordCheck("Automation contract", () =>
            {
                _ = ReadCoreInitialized();
                VerifyMouseModeSelection(HostMouseMode.Pan);
                RefreshStatus();
            });
            RecordCheck("Load vector layer", LoadTestLayer);
            RecordCheck(
                "Projection automation",
                VerifyProjectionAutomation);
            RecordCheck("Invalid dataset handling", VerifyInvalidDatasetHandling);
            await RecordCheckAsync("GDAL COM event sinks", VerifyGdalEventSinksAsync);
            RecordCheck("Rendering backends", VerifyRenderingBackendsWhereSupported);

            RecordCheck("Resize", VerifyResize);
            await RecordCheckAsync("Repaint", VerifyRepaintAsync);
            RecordCheck(
                "Mouse mode selected before recreation",
                () => SelectMouseModeFromToolbar(HostMouseMode.ZoomOut));
            RecordCheck("Dispose", VerifyDispose);
            RecordCheck("Recreation", CreateHostedControl);
            RecordCheck("Recreated automation contract", () =>
            {
                _ = ReadCoreInitialized();
                VerifyMouseModeSelection(HostMouseMode.ZoomOut);
                RefreshStatus();
            });
            RecordCheck("Reload vector layer", LoadTestLayer);
            await RecordCheckAsync("Recreated repaint", VerifyRepaintAsync);
            RecordMeasurementCheck("Point and polyline rendering", VerifyGeometryFamilyRendering);
            RecordCheck("Multiple datasets and stable layer IDs", VerifyMultipleDatasetLoading);
            RecordCheck(
                "Layer control synchronization and commands",
                VerifyLayerControlIntegration);
            RecordCheck("Mixed geometry rendering", VerifyMixedGeometryRendering);
            RecordCheck("Invalid layer ID handling", VerifyInvalidLayerIdHandling);
            RecordCheck("Zoom to individual layers", VerifyZoomToLayers);
            RecordCheck("Zoom in and zoom out", VerifyZoomInAndOut);
            RecordCheck("Pan", VerifyPan);
            RecordCheck("ZoomAt", VerifyZoomAt);
            RecordCheck("Zoom to map", VerifyFitToMap);
            RecordCheck("Navigation after resizing", VerifyNavigationAfterResize);
            await RecordActionCheckAsync(
                "Space-key pan, mouse zoom, and cursors",
                VerifyMouseInteractionAsync);
            RecordCheck("Clear and reload layers", VerifyClearAndReload);
            RecordMeasurementCheck(
                "Small, medium, and large point performance",
                VerifyPointPerformance);
            RecordCheck("Navigation on an empty map", VerifyEmptyMapNavigation);
            await RecordCheckAsync(
                "Interactive load rendering status",
                VerifyInteractiveLoadStatusAsync);
            RecordCheck("Final dispose", VerifyDispose);

            if (_reportWriteError is not null)
            {
                throw new InvalidOperationException(
                    $"Could not write the automated result file '{_options.ResultsPath}'.",
                    _reportWriteError);
            }

            ExitCode = 0;
            int skippedCount;
            lock (_resultsLock)
            {
                skippedCount = _results.Count(result => result.Skipped);
            }
            _renderingStatusLabel.Text = skippedCount == 0
                ? "Automated hosting checks passed."
                : $"Automated hosting checks passed; {skippedCount} skipped.";
        }
        catch (Exception exception)
        {
            ExitCode = 1;
            DisposeHostedControl();
            _renderingStatusLabel.Text = $"Rendering: {ExplainFailure(exception)}";
        }
        finally
        {
            _watchdogCancellation.Cancel();
            SaveResults();
            Close();
        }
    }

    private void VerifyPrerequisites()
    {
        if (IntPtr.Size != (ExpectedMachine == 0x8664 ? 8 : 4))
        {
            throw new InvalidOperationException(
                $"This host must run as {ExpectedArchitecture}; its process architecture does not match.");
        }

        string directory = AppContext.BaseDirectory;
        string controlPath = Path.Combine(directory, "MapWinGIS.ocx");
        string corePath = Path.Combine(directory, "MapWinGIS.Core.dll");

        VerifyFileArchitecture(controlPath);
        VerifyFileArchitecture(corePath);

        foreach (string runtimeDirectory in new[] { "gdal-data", "proj" })
        {
            if (!Directory.Exists(Path.Combine(directory, runtimeDirectory)))
            {
                throw new FileNotFoundException(
                    $"Required runtime data folder '{runtimeDirectory}' is missing beside the host.");
            }
        }

        foreach (string datasetPath in GeometryDatasetPaths.Concat(
                     [MediumPointDatasetPath, LargePointDatasetPath]))
        {
            if (!File.Exists(datasetPath))
            {
                throw new FileNotFoundException(
                    "A generated vector test dataset is missing.",
                    datasetPath);
            }
        }
    }

    private void CreateTestDataset()
    {
        Directory.CreateDirectory(_testDatasetDirectory);
        ShapefileFixture.WritePolygons(
            TestDatasetPath,
            [
                [(0, 0), (0, 2), (1.5, 2), (1.5, 0), (0, 0)],
                [(2.5, 0), (2.5, 2), (4, 2), (4, 0), (2.5, 0)]
            ]);
        ShapefileFixture.WritePoints(
            PointDatasetPath,
            [(0.25, 0.25), (2, 1), (3.75, 1.75)],
            includeNullRecord: true);
        ShapefileFixture.WriteMultiPoints(
            MultiPointDatasetPath,
            [
                [(0.5, 1.5), (1, 0.5), (3, 1.5), (3.5, 0.5)]
            ]);
        ShapefileFixture.WritePolylines(
            PolylineDatasetPath,
            [
                [(0.25, 0.5), (1.25, 1.5), (2, 1)],
                [(2.25, 0.25), (3.75, 0.25)]
            ]);
        ShapefileFixture.WriteMultipartPolylines(
            MultipartPolylineDatasetPath,
            [
                [
                    [(0.25, 1.75), (1.25, 0.25)],
                    [(2.75, 0.25), (3.75, 1.75)]
                ]
            ]);
        ShapefileFixture.WritePoints(
            MediumPointDatasetPath,
            ShapefileFixture.CreatePointGrid(50, 20));
        ShapefileFixture.WritePoints(
            LargePointDatasetPath,
            ShapefileFixture.CreatePointGrid(100, 100));

        var raster = new StringBuilder();
        raster.AppendLine("ncols 512");
        raster.AppendLine("nrows 512");
        raster.AppendLine("xllcorner 0");
        raster.AppendLine("yllcorner 0");
        raster.AppendLine("cellsize 1");
        raster.AppendLine("NODATA_value -9999");
        for (int row = 0; row < 512; row++)
        {
            for (int column = 0; column < 512; column++)
            {
                raster.Append("1 ");
            }
            raster.AppendLine();
        }
        File.WriteAllText(TestRasterPath, raster.ToString());
    }

    private static void VerifyFileArchitecture(string path)
    {
        if (!File.Exists(path))
        {
            throw new FileNotFoundException($"Required native file was not found: '{path}'.", path);
        }

        using var stream = File.OpenRead(path);
        using var reader = new BinaryReader(stream);
        if (reader.ReadUInt16() != 0x5a4d)
        {
            throw new InvalidDataException($"'{path}' is not a valid Windows executable.");
        }

        stream.Position = 0x3c;
        int headerOffset = reader.ReadInt32();
        if (headerOffset < 0 || headerOffset > stream.Length - 6)
        {
            throw new InvalidDataException($"'{path}' has an invalid PE header.");
        }

        stream.Position = headerOffset;
        if (reader.ReadUInt32() != 0x00004550)
        {
            throw new InvalidDataException($"'{path}' has an invalid PE signature.");
        }

        ushort machine = reader.ReadUInt16();
        if (machine != ExpectedMachine)
        {
            string actual = machine switch
            {
                0x014c => "x86",
                0x8664 => "x64",
                _ => $"unknown (0x{machine:x4})"
            };
            throw new BadImageFormatException(
                $"Architecture mismatch: '{Path.GetFileName(path)}' is {actual}, but this host is {ExpectedArchitecture}.");
        }
    }

    private void CreateHostedControl()
    {
        DisposeHostedControl();

        var host = new ActiveXHostControl { Dock = DockStyle.Fill };
        EnableDatasetDrop(host);
        _surfacePanel.Controls.Add(host);
        _host = host;
        host.CreateControl();
        _ = host.Handle;

        if (!host.IsHandleCreated || host.AutomationObject is null)
        {
            throw new InvalidOperationException(
                "AxHost did not create a window and automation object for the ActiveX control.");
        }

        _layerControl.Map = host;
        if (_options.Automated)
        {
            ((IMapWinGISControlTiles)host.AutomationObject!).TileLayerVisible = false;
        }
        ApplyMouseMode(_selectedMouseMode);
        Application.DoEvents();
        DrainDiagnostics();
        LogHostDiagnostic("ActiveX control activated.");
    }

    private bool ReadCoreInitialized()
    {
        if (_host is null)
        {
            throw new InvalidOperationException("The ActiveX control has not been created.");
        }

        dynamic automation = _host.AutomationObject ??
            throw new InvalidOperationException("The ActiveX automation object is unavailable.");
        return (bool)automation.CoreInitialized;
    }

    private void LoadTestLayer()
    {
        if (_host?.AutomationObject is not object automationObject)
        {
            throw new InvalidOperationException("The ActiveX automation object is unavailable.");
        }

        dynamic automation = automationObject;
        LogHostDiagnostic($"Loading test vector layer '{TestDatasetPath}'.");
        automation.LoadVectorDataset(TestDatasetPath);
        if (!(bool)automation.LayerLoaded || (long)automation.FeatureCount != 2)
        {
            throw new InvalidOperationException(
                "The control did not load the two-feature polygon test layer.");
        }

        VerifyCoreInitialized("vector dataset load");
        RefreshStatus();
    }

    private long AddVectorDataset(string path, List<string> warnings)
    {
        if (_host?.AutomationObject is not object automationObject)
        {
            throw new InvalidOperationException("The ActiveX automation object is unavailable.");
        }

        dynamic automation = automationObject;
        LogHostDiagnostic($"Loading vector dataset '{path}'.");
        int previousLayerCount = (int)automation.LayerCount;
        long previousFeatureCount = (long)automation.FeatureCount;
        var loadWatch = Stopwatch.StartNew();
        long layerId = (long)automation.LoadVectorDatasetEx(path);
        loadWatch.Stop();
        _lastLoadMilliseconds = loadWatch.Elapsed.TotalMilliseconds;
        _awaitingFirstPaint = true;
        _firstPaintMilliseconds = null;
        UpdateTimingLabel();
        // The load is committed. Metadata failures must not hide the layer or report a failed load.
        try
        {
            int currentLayerCount = (int)automation.LayerCount;
            long currentFeatureCount = (long)automation.FeatureCount;
            if (layerId <= 0 ||
                currentLayerCount != previousLayerCount + 1 ||
                currentFeatureCount < previousFeatureCount)
            {
                throw new InvalidOperationException(
                    "The control returned inconsistent layer information.");
            }

            // This aggregate delta is valid only for one load at a time on the UI thread.
            long featureCount = currentFeatureCount - previousFeatureCount;
            long indexedLayerId = (long)automation.GetLayerId(previousLayerCount);
            long indexedFeatureCount =
                (long)automation.GetLayerFeatureCount(layerId);
            if (indexedLayerId != layerId ||
                indexedFeatureCount != featureCount)
            {
                throw new InvalidOperationException(
                    $"Layer metadata mismatch: expected layer ID {layerId} with {featureCount} features, " +
                    $"but index {previousLayerCount} reports ID {indexedLayerId} with {indexedFeatureCount} features.");
            }
        }
        catch (Exception exception)
        {
            warnings.Add($"{path}: loaded as layer {layerId}, but metadata could not be verified. {ExplainOperationFailure(exception)}");
        }

        return layerId;
    }

    private async Task<long> AddVectorDatasetAsync(
        string path,
        List<string> warnings)
    {
        if (_host?.AutomationObject is not object automationObject)
        {
            throw new InvalidOperationException(
                "The ActiveX automation object is unavailable.");
        }

        dynamic automation = automationObject;
        LogHostDiagnostic($"Starting asynchronous vector dataset load '{path}'.");
        int previousLayerCount = (int)automation.LayerCount;
        long previousFeatureCount = (long)automation.FeatureCount;
        var loadWatch = Stopwatch.StartNew();
        double? loadMilliseconds = null;
        double? firstPaintMilliseconds = null;
        // Measure inside the completion event: the control has committed the
        // layer, and no later cached blit can be mistaken for the first frame.
        VectorLoadResult result = await VectorLoadClient.LoadAsync(
            automationObject,
            path,
            CancellationToken.None,
            () =>
            {
                loadMilliseconds = loadWatch.Elapsed.TotalMilliseconds;
                var paintWatch = Stopwatch.StartNew();
                _host?.Invalidate(true);
                _host?.Update();
                firstPaintMilliseconds = paintWatch.Elapsed.TotalMilliseconds;
            });
        loadWatch.Stop();
        if (result.CompletedOperationId is null)
        {
            throw new InvalidOperationException(
                "The vector load completion event was not observed.");
        }
        if (result.CompletedOperationId != result.OperationId ||
            result.Cancelled ||
            !result.Succeeded)
        {
            throw new InvalidOperationException(
                string.IsNullOrWhiteSpace(result.Diagnostics)
                    ? result.Summary
                    : result.Diagnostics);
        }

        _lastLoadMilliseconds = loadMilliseconds ?? loadWatch.Elapsed.TotalMilliseconds;
        _awaitingFirstPaint = false;
        _firstPaintMilliseconds = firstPaintMilliseconds;
        UpdateTimingLabel();
        try
        {
            int currentLayerCount = (int)automation.LayerCount;
            long currentFeatureCount = (long)automation.FeatureCount;
            if (result.LayerId <= 0 ||
                currentLayerCount != previousLayerCount + 1 ||
                currentFeatureCount < previousFeatureCount)
            {
                throw new InvalidOperationException(
                    "The control returned inconsistent layer information.");
            }

            long featureCount = currentFeatureCount - previousFeatureCount;
            long indexedLayerId =
                (long)automation.GetLayerId(previousLayerCount);
            long indexedFeatureCount =
                (long)automation.GetLayerFeatureCount(result.LayerId);
            if (indexedLayerId != result.LayerId ||
                indexedFeatureCount != featureCount)
            {
                throw new InvalidOperationException(
                    $"Layer metadata mismatch: expected layer ID {result.LayerId} with {featureCount} features, " +
                    $"but index {previousLayerCount} reports ID {indexedLayerId} with {indexedFeatureCount} features.");
            }
        }
        catch (Exception exception)
        {
            warnings.Add(
                $"{path}: loaded as layer {result.LayerId}, but metadata could not be verified. {ExplainOperationFailure(exception)}");
        }

        return result.LayerId;
    }

    private async void OpenVectorDatasets()
    {
        using var dialog = new OpenFileDialog
        {
            Title = "Open vector datasets",
            Filter =
                "Vector datasets (*.geojson;*.shp;*.gpkg;*.kml;*.gml;*.tab;*.mif)|" +
                "*.geojson;*.shp;*.gpkg;*.kml;*.gml;*.tab;*.mif|" +
                "All files (*.*)|*.*",
            Multiselect = true,
            CheckFileExists = true
        };
        if (dialog.ShowDialog(this) == DialogResult.OK)
        {
            LogHostDiagnostic(
                $"Opening {dialog.FileNames.Length} selected vector dataset(s).");
            await LoadDatasetsInteractivelyAsync(dialog.FileNames);
        }
    }

    /// <summary>
    /// Loads datasets and reports failures to the user.
    /// </summary>
    /// <returns>
    /// The combined failure and warning message in automated mode, or
    /// <see langword="null"/>. Returning the message instead of throwing keeps
    /// async-void UI callers from raising unhandled exceptions.
    /// </returns>
    private async Task<string?> LoadDatasetsInteractivelyAsync(IEnumerable<string> paths)
    {
        if (_loadingDatasets)
        {
            _renderingStatusLabel.Text =
                "Rendering: a vector dataset load is already in progress.";
            return null;
        }

        _loadingDatasets = true;
        List<string> failures = [];
        List<string> warnings = [];
        try
        {
            foreach (string path in paths)
            {
                try
                {
                    if (_host?.AutomationObject is not object automationObject)
                    {
                        throw new InvalidOperationException(
                            "The ActiveX automation object is unavailable.");
                    }

                    var projection =
                        (IMapWinGISControlProjection)automationObject;
                    ProjectionMismatchChoice choice =
                        ChooseProjectionMismatch(path, projection);
                    if (choice == ProjectionMismatchChoice.Cancel)
                    {
                        continue;
                    }

                    long layerId = await AddVectorDatasetAsync(path, warnings);
                    if (choice == ProjectionMismatchChoice.Reproject)
                    {
                        LogHostDiagnostic(
                            $"Applying display reprojection to layer {layerId}.");
                        projection.ReprojectLayer(layerId);
                    }
                }
                catch (Exception exception)
                {
                    string failure = ExplainOperationFailure(exception);
                    LogHostDiagnostic($"Failed to load '{path}': {failure}");
                    failures.Add($"{path}: {failure}");
                }
            }

            try
            {
                RepaintHost();
                RefreshStatus();
            }
            catch (Exception exception)
            {
                warnings.Add($"Could not refresh the control status: {ExplainOperationFailure(exception)}");
            }
        }
        finally
        {
            _loadingDatasets = false;
        }

        if (failures.Count > 0 || warnings.Count > 0)
        {
            string message = string.Join(Environment.NewLine, failures.Concat(warnings));
            _renderingStatusLabel.Text = $"Rendering: {message}";
            if (_options.Automated)
            {
                return message;
            }
            MessageBox.Show(
                this,
                message,
                "Vector dataset load results",
                MessageBoxButtons.OK,
                MessageBoxIcon.Warning);
        }
        return null;
    }

    private ProjectionMismatchChoice ChooseProjectionMismatch(
        string path,
        IMapWinGISControlProjection projection)
    {
        projection.ProbeVectorProjection(
            path,
            out int layerEpsg,
            out string layerWkt,
            out bool sameProjection);
        string mapWkt = projection.MapProjection;
        if (string.IsNullOrWhiteSpace(mapWkt) ||
            string.IsNullOrWhiteSpace(layerWkt))
        {
            return ProjectionMismatchChoice.LoadAsIs;
        }

        int mapEpsg = projection.MapEpsg;
        LogHostDiagnostic(
            $"Probed '{path}': layer EPSG {(layerEpsg >= 0 ? layerEpsg : "-")}, " +
            $"map EPSG {(mapEpsg >= 0 ? mapEpsg : "-")}, " +
            $"same projection: {sameProjection}.");
        if (sameProjection)
        {
            return ProjectionMismatchChoice.LoadAsIs;
        }
        if (_options.Automated)
        {
            return ProjectionMismatchChoice.LoadAsIs;
        }

        using var dialog = new ProjectionMismatchDialog(
            Path.GetFileName(path),
            DescribeProjection(layerEpsg, layerWkt),
            DescribeProjection(mapEpsg, mapWkt));
        return dialog.ShowDialog(this) == DialogResult.OK
            ? dialog.Choice
            : ProjectionMismatchChoice.Cancel;
    }

    private static string DescribeProjection(int epsg, string wkt)
    {
        int openingQuote = wkt.IndexOf("[\"", StringComparison.Ordinal);
        string? name = null;
        if (openingQuote >= 0)
        {
            int nameStart = openingQuote + 2;
            int nameEnd = wkt.IndexOf('"', nameStart);
            if (nameEnd > nameStart)
            {
                name = wkt[nameStart..nameEnd];
            }
        }
        if (epsg >= 0)
        {
            return name is null
                ? $"EPSG: {epsg}"
                : $"{name} (EPSG: {epsg})";
        }
        if (name is not null)
        {
            return $"{name} (EPSG: unknown)";
        }
        return "Unknown (EPSG: -)";
    }

    private void ClearLayers()
    {
        try
        {
            ClearLoadedLayers();
        }
        catch (Exception exception)
        {
            ShowOperationError(exception);
        }
    }

    private void ClearLoadedLayers()
    {
        if (_host?.AutomationObject is not object automationObject)
        {
            throw new InvalidOperationException("The ActiveX automation object is unavailable.");
        }

        dynamic automation = automationObject;
        LogHostDiagnostic("Clearing all vector layers and the map projection.");
        automation.ClearLayers();
        FlushLayerControlEvents();
        if ((int)automation.LayerCount != 0 || (long)automation.FeatureCount != 0 ||
            (bool)automation.LayerLoaded ||
            _layerControl.DisplayedLayers.Count != 0)
        {
            throw new InvalidOperationException(
                "The control still reports loaded layers after clearing them.");
        }

        // The control keeps the map projection after clearing layers. This
        // host starts over, so the next loaded layer sets the projection.
        var projection = (IMapWinGISControlProjection)automationObject;
        projection.MapProjection = string.Empty;
        if (projection.MapEpsg >= 0 ||
            !string.IsNullOrEmpty(projection.MapProjection))
        {
            throw new InvalidOperationException(
                "The control still reports a map projection after clearing it.");
        }

        RepaintHost();
        RefreshStatus();
    }

    private void VerifyInvalidDatasetHandling()
    {
        dynamic automation = GetAutomation();
        int previousLayerCount = (int)automation.LayerCount;
        long previousFeatureCount = (long)automation.FeatureCount;
        long previousLayerId = (long)automation.GetLayerId(0);
        string missingPath = Path.Combine(_testDatasetDirectory, "missing.geojson");

        ExpectComFailure(
            () =>
            {
                _ = automation.LoadVectorDatasetEx(missingPath);
            },
            HResultFail,
            "loading a missing dataset");

        if ((int)automation.LayerCount != previousLayerCount ||
            (long)automation.FeatureCount != previousFeatureCount ||
            (long)automation.GetLayerId(0) != previousLayerId)
        {
            throw new InvalidOperationException(
                "A failed dataset load changed the existing layers or feature count.");
        }
    }

    private void VerifyMultipleDatasetLoading()
    {
        ClearLoadedLayers();
        List<string> warnings = [];
        long[] layerIds = GeometryDatasetPaths
            .Select(path => AddVectorDataset(path, warnings))
            .ToArray();
        if (warnings.Count > 0)
        {
            throw new InvalidOperationException(string.Join(Environment.NewLine, warnings));
        }

        dynamic automation = GetAutomation();
        long[] expectedFeatureCounts =
            GeometryDatasets.Select(dataset => dataset.FeatureCount).ToArray();
        if (layerIds.Any(layerId => layerId <= 0) ||
            layerIds.Distinct().Count() != layerIds.Length ||
            !layerIds.Select(layerId =>
                (long)automation.GetLayerFeatureCount(layerId)).SequenceEqual(
                expectedFeatureCounts) ||
            (int)automation.LayerCount != GeometryDatasetPaths.Length ||
            (long)automation.FeatureCount != expectedFeatureCounts.Sum() ||
            !layerIds.Select((layerId, index) =>
                (long)automation.GetLayerId(index) == layerId).All(matches => matches))
        {
            throw new InvalidOperationException(
                "The geometry-family layers have inconsistent IDs or feature counts.");
        }

        VerifyLayerControlMatchesAutomation();
    }

    private void VerifyLayerControlIntegration()
    {
        dynamic automation = GetAutomation();
        MapLayer topLayer = _layerControl.DisplayedLayers[0];
        string originalName = topLayer.Name;
        int originalPosition = topLayer.Position;
        Exception? operationFailure = null;

        try
        {
            VerifyLayerControlMatchesAutomation();

            _layerControl.SelectLayerForTesting(topLayer.Id);
            _layerControl.SetLayerVisibleThroughUiForTesting(topLayer.Id, false);
            FlushLayerControlEvents();
            if ((bool)automation.GetLayerVisible(topLayer.Id) ||
                _layerControl.IsItemCheckedForTesting(topLayer.Id))
            {
                throw new InvalidOperationException(
                    "The layer control did not hide the selected layer.");
            }

            automation.SetLayerVisible(topLayer.Id, true);
            FlushLayerControlEvents();
            if (!(bool)automation.GetLayerVisible(topLayer.Id) ||
                !_layerControl.IsItemCheckedForTesting(topLayer.Id))
            {
                throw new InvalidOperationException(
                    "The layer control did not reflect the API visibility change.");
            }

            string renamed = $"{originalName} renamed";
            _layerControl.RenameLayerThroughUiForTesting(topLayer.Id, renamed);
            FlushLayerControlEvents();
            if ((string)automation.GetLayerName(topLayer.Id) != renamed ||
                _layerControl.DisplayedLayers.Single(layer =>
                    layer.Id == topLayer.Id).Name != renamed)
            {
                throw new InvalidOperationException(
                    "The layer control did not rename the selected layer.");
            }

            automation.SetLayerName(topLayer.Id, originalName);
            FlushLayerControlEvents();
            if (_layerControl.DisplayedLayers.Single(layer =>
                    layer.Id == topLayer.Id).Name != originalName)
            {
                throw new InvalidOperationException(
                    "The layer control did not reflect the API name change.");
            }

            _layerControl.SelectLayerForTesting(topLayer.Id);
            _layerControl.ClickMoveDownForTesting();
            FlushLayerControlEvents();
            if ((int)automation.GetLayerPosition(topLayer.Id) != originalPosition - 1)
            {
                throw new InvalidOperationException(
                    "The layer control did not move the selected layer.");
            }
            VerifyLayerControlMatchesAutomation();

            automation.MoveLayer(topLayer.Id, originalPosition);
            FlushLayerControlEvents();
            VerifyLayerControlMatchesAutomation();

            _layerControl.SelectLayerForTesting(topLayer.Id);
            _layerControl.ClickRemoveForTesting();
            FlushLayerControlEvents();
            if ((int)automation.LayerCount != GeometryDatasets.Length - 1 ||
                _layerControl.DisplayedLayers.Any(layer => layer.Id == topLayer.Id))
            {
                throw new InvalidOperationException(
                    "The layer control did not remove the selected layer.");
            }

            long apiRemovedId =
                (long)automation.GetLayerId((int)automation.LayerCount - 1);
            automation.RemoveLayer(apiRemovedId);
            FlushLayerControlEvents();
            if (_layerControl.DisplayedLayers.Any(layer => layer.Id == apiRemovedId))
            {
                throw new InvalidOperationException(
                    "The layer control did not reflect an API layer removal.");
            }

            automation.ClearLayers();
            FlushLayerControlEvents();
            if ((int)automation.LayerCount != 0 ||
                _layerControl.DisplayedLayers.Count != 0)
            {
                throw new InvalidOperationException(
                    "The layer control did not reflect an API clear operation.");
            }
        }
        catch (Exception exception)
        {
            operationFailure = exception;
            throw;
        }
        finally
        {
            try
            {
                ClearLoadedLayers();
                List<string> warnings = [];
                foreach (string path in GeometryDatasetPaths)
                {
                    AddVectorDataset(path, warnings);
                }
                if (warnings.Count > 0)
                {
                    throw new InvalidOperationException(
                        string.Join(Environment.NewLine, warnings));
                }
                VerifyLayerControlMatchesAutomation();
            }
            catch (Exception exception) when (operationFailure is not null)
            {
                LogHostDiagnostic(
                    $"Layer control cleanup also failed: {ExplainOperationFailure(exception)}");
            }
        }
    }

    private void VerifyLayerControlMatchesAutomation()
    {
        FlushLayerControlEvents();
        dynamic automation = GetAutomation();
        int layerCount = (int)automation.LayerCount;
        IReadOnlyList<MapLayer> displayed = _layerControl.DisplayedLayers;
        if (displayed.Count != layerCount)
        {
            throw new InvalidOperationException(
                $"The layer control shows {displayed.Count} layers, but the map reports {layerCount}.");
        }

        long[] engineIds = Enumerable.Range(0, layerCount)
            .Select(position => (long)automation.GetLayerId(position))
            .ToArray();
        if (!displayed.Select(layer => layer.Id).SequenceEqual(engineIds.Reverse()))
        {
            throw new InvalidOperationException(
                "The layer control's display order does not follow the engine positions.");
        }

        foreach (MapLayer layer in displayed)
        {
            if (layer.Position != (int)automation.GetLayerPosition(layer.Id) ||
                layer.Name != (string)automation.GetLayerName(layer.Id) ||
                layer.Visible != (bool)automation.GetLayerVisible(layer.Id) ||
                layer.GeometryType != (int)automation.GetLayerGeometryType(layer.Id) ||
                layer.FeatureCount != (long)automation.GetLayerFeatureCount(layer.Id) ||
                layer.SourcePath != (string)automation.GetLayerSourcePath(layer.Id) ||
                (int)layer.Kind != (int)automation.GetLayerKind(layer.Id))
            {
                throw new InvalidOperationException(
                    $"The layer control metadata for layer {layer.Id} does not match the map.");
            }
        }
    }

    private void FlushLayerControlEvents()
    {
        var deadline = Stopwatch.StartNew();
        while (deadline.Elapsed < TimeSpan.FromSeconds(2))
        {
            Application.DoEvents();
            if (LayerControlMatchesAutomation())
            {
                return;
            }

            Thread.Sleep(10);
        }

        throw new TimeoutException(
            "The layer control did not synchronize with the ActiveX map within two seconds.");
    }

    private bool LayerControlMatchesAutomation()
    {
        dynamic automation = GetAutomation();
        IReadOnlyList<MapLayer> displayed = _layerControl.DisplayedLayers;
        int layerCount = (int)automation.LayerCount;
        if (displayed.Count != layerCount)
        {
            return false;
        }

        for (int position = 0; position < layerCount; position++)
        {
            MapLayer layer = displayed[layerCount - position - 1];
            long layerId = (long)automation.GetLayerId(position);
            if (layer.Id != layerId ||
                layer.Position != (int)automation.GetLayerPosition(layerId) ||
                layer.Name != (string)automation.GetLayerName(layerId) ||
                layer.Visible != (bool)automation.GetLayerVisible(layerId) ||
                layer.GeometryType != (int)automation.GetLayerGeometryType(layerId) ||
                layer.FeatureCount != (long)automation.GetLayerFeatureCount(layerId) ||
                layer.SourcePath != (string)automation.GetLayerSourcePath(layerId) ||
                (int)layer.Kind != (int)automation.GetLayerKind(layerId))
            {
                return false;
            }
        }

        return true;
    }

    private string VerifyGeometryFamilyRendering()
    {
        dynamic automation = GetAutomation();
        string previousPreference = automation.RenderingBackendPreference;
        var observations = new List<string>();
        try
        {
            foreach (GeometryDataset dataset in GeometryDatasets)
            {
                ClearLoadedLayers();
                List<string> warnings = [];
                long layerId = AddVectorDataset(dataset.Path, warnings);
                if (warnings.Count > 0 ||
                    (long)automation.GetLayerFeatureCount(layerId) != dataset.FeatureCount)
                {
                    throw new InvalidOperationException(
                        $"The {dataset.Name} fixture did not load with the expected feature count. " +
                        string.Join(Environment.NewLine, warnings));
                }

                foreach (string preference in new[] { "GDI", "OpenGL" })
                {
                    automation.RenderingBackendPreference = preference;
                    automation.FitToMap();
                    RenderColorMetrics metrics = WaitForRenderedColors(
                        dataset.HasFill
                            ? colors => colors.FillPixelCount > 0
                            : colors => colors.OutlinePixelCount > 0);
                    string actualBackend = automation.RenderingBackend;
                    string renderingStatus = automation.RenderingStatus;
                    if (preference == "GDI" && actualBackend != "GDI")
                    {
                        throw new InvalidOperationException(
                            $"The GDI request for {dataset.Name} used '{actualBackend}'.");
                    }
                    if (actualBackend is not "GDI" and not "OpenGL")
                    {
                        throw new InvalidOperationException(
                            $"The control reported unknown backend '{actualBackend}' for {dataset.Name}.");
                    }

                    bool missingExpectedColor = dataset.HasFill
                        ? metrics.FillPixelCount == 0
                        : metrics.OutlinePixelCount == 0;
                    if (missingExpectedColor)
                    {
                        throw new InvalidOperationException(
                            $"The {dataset.Name} fixture did not paint with {preference} " +
                            $"(actual backend '{actualBackend}'). " +
                            $"Fill={metrics.FillPixelCount}, outline={metrics.OutlinePixelCount}, " +
                            $"geometryType={automation.GetLayerGeometryType(layerId)}, " +
                            $"status='{renderingStatus}'.");
                    }
                    observations.Add(
                        $"{dataset.Name}: requested {preference}, actual {actualBackend}; {renderingStatus}");
                }
            }
        }
        finally
        {
            automation.RenderingBackendPreference = previousPreference;
        }

        return string.Join("; ", observations);
    }

    private void VerifyMixedGeometryRendering()
    {
        dynamic automation = GetAutomation();
        string previousPreference = automation.RenderingBackendPreference;
        try
        {
            foreach (string preference in new[] { "GDI", "OpenGL" })
            {
                automation.RenderingBackendPreference = preference;
                automation.FitToMap();
                RenderColorMetrics pointMetrics = new(0, 0);
                RenderColorMetrics polylineMetrics = new(0, 0);
                RenderColorMetrics metrics = WaitForRenderedColors(
                    colors =>
                    {
                        pointMetrics =
                            MeasureRenderedColors(GetHostSampleBounds(2.0, 1.0, radius: 8));
                        polylineMetrics =
                            MeasureRenderedColors(GetHostSampleBounds(2.35, 0.25, radius: 8));
                        return colors.FillPixelCount > 0 &&
                            colors.OutlinePixelCount > 0 &&
                            pointMetrics.FillPixelCount > 0 &&
                            polylineMetrics.OutlinePixelCount > 0;
                    });
                if (metrics.FillPixelCount == 0 || metrics.OutlinePixelCount == 0 ||
                    pointMetrics.FillPixelCount == 0 ||
                    polylineMetrics.OutlinePixelCount == 0)
                {
                    throw new InvalidOperationException(
                        $"The mixed point, polyline, and polygon layers did not paint with {preference}. " +
                        $"Whole scene fill={metrics.FillPixelCount}, outline={metrics.OutlinePixelCount}; " +
                        $"point fill={pointMetrics.FillPixelCount}; " +
                        $"polyline outline={polylineMetrics.OutlinePixelCount}.");
                }
            }

            VerifyLayerTotals(GeometryDatasets.Length, GeometryFeatureCount);
        }
        finally
        {
            automation.RenderingBackendPreference = previousPreference;
            RepaintHost();
        }
    }

    private string VerifyPointPerformance()
    {
        dynamic automation = GetAutomation();
        string previousPreference = automation.RenderingBackendPreference;
        var measurements = new List<string>();
        try
        {
            automation.RenderingBackendPreference = "GDI";
            foreach (PerformanceDataset dataset in new PerformanceDataset[]
            {
                new(PointDatasetPath, "small", 4),
                new(MediumPointDatasetPath, "medium", 1_000),
                new(LargePointDatasetPath, "large", 10_000)
            })
            {
                ClearLoadedLayers();
                List<string> warnings = [];
                long layerId = AddVectorDataset(dataset.Path, warnings);
                if (warnings.Count > 0 ||
                    (long)automation.GetLayerFeatureCount(layerId) != dataset.FeatureCount)
                {
                    throw new InvalidOperationException(
                        $"The {dataset.Name} performance fixture did not load.");
                }

                RepaintHost();
                double loadMilliseconds = _lastLoadMilliseconds ??
                    throw new InvalidOperationException("No load timing was recorded.");
                double firstFrameMilliseconds = _firstPaintMilliseconds ??
                    throw new InvalidOperationException("No first-frame timing was recorded.");
                double steadyFrameMilliseconds = MeasureFrame(
                    () => RepaintHost(),
                    count: 3);
                double panMilliseconds = MeasureFrame(() =>
                {
                    automation.Pan(0.1, -0.1);
                    RepaintHost();
                });
                double zoomMilliseconds = MeasureFrame(() =>
                {
                    automation.ZoomAt(_host!.Width / 2.0, _host.Height / 2.0, ZoomStep);
                    RepaintHost();
                });
                using Process process = Process.GetCurrentProcess();
                double privateMemoryMiB =
                    process.PrivateMemorySize64 / 1_048_576.0;
                measurements.Add(
                    $"{dataset.Name}={dataset.FeatureCount}: load {loadMilliseconds:0.0} ms, " +
                    $"first {firstFrameMilliseconds:0.0} ms, steady {steadyFrameMilliseconds:0.0} ms, " +
                    $"pan {panMilliseconds:0.0} ms, zoom {zoomMilliseconds:0.0} ms, " +
                    $"private memory {privateMemoryMiB:0.0} MiB");
            }
        }
        finally
        {
            automation.RenderingBackendPreference = previousPreference;
        }

        return string.Join("; ", measurements);
    }

    private static double MeasureFrame(Action action, int count = 1)
    {
        double elapsed = 0;
        for (int index = 0; index < count; index++)
        {
            var watch = Stopwatch.StartNew();
            action();
            watch.Stop();
            elapsed += watch.Elapsed.TotalMilliseconds;
        }
        return elapsed / count;
    }

    private void VerifyInvalidLayerIdHandling()
    {
        dynamic automation = GetAutomation();
        ExpectComFailure(
            () => automation.ZoomToLayer(long.MaxValue),
            HResultInvalidArgument,
            "zooming to an unknown layer ID",
            HResultDispatchException);
        VerifyLayerTotals(GeometryDatasetPaths.Length, GeometryFeatureCount);
    }

    private void VerifyZoomToLayers()
    {
        dynamic automation = GetAutomation();
        for (int index = 0; index < (int)automation.LayerCount; index++)
        {
            automation.ZoomToLayer((long)automation.GetLayerId(index));
            RepaintHost();
        }

        VerifyLayerTotals(GeometryDatasetPaths.Length, GeometryFeatureCount);
    }

    private void VerifyZoomInAndOut()
    {
        VerifyNavigation(automation =>
        {
            automation.ZoomIn(ZoomStep);
            automation.ZoomOut(ZoomStep);
        });
    }

    private void VerifyPan()
    {
        VerifyNavigation(automation => automation.Pan(1.0, -1.0));
    }

    private void VerifyZoomAt()
    {
        ActiveXHostControl host = _host ??
            throw new InvalidOperationException("The ActiveX control has not been created.");
        VerifyNavigation(automation =>
        {
            automation.ZoomAt(host.Width / 2.0, host.Height / 2.0, ZoomStep);
        });
    }

    private void VerifyFitToMap()
    {
        VerifyNavigation(automation => automation.FitToMap());
    }

    private void VerifyNavigationAfterResize()
    {
        if (_host is null)
        {
            throw new InvalidOperationException("The ActiveX control has not been created.");
        }

        ActiveXHostControl host = _host;
        ClientSize = new Size(900, 600);
        PerformLayout();
        Application.DoEvents();
        if (host.Bounds != _surfacePanel.ClientRectangle)
        {
            throw new InvalidOperationException(
                $"The hosted surface did not follow the resized panel. Control={host.Bounds}, panel={_surfacePanel.ClientRectangle}.");
        }

        VerifyNavigation(automation =>
        {
            automation.ZoomIn(ZoomStep);
            automation.Pan(1.0, -1.0);
            automation.ZoomAt(host.Width / 2.0, host.Height / 2.0, ZoomStep);
            automation.FitToMap();
        });
    }

    private async Task<CheckOutcome> VerifyMouseInteractionAsync()
    {
        ActiveXHostControl host = _host ??
            throw new InvalidOperationException("The ActiveX control has not been created.");
        dynamic automation = GetAutomation();
        automation.FitToMap();
        SelectMouseModeFromToolbar(HostMouseMode.ZoomOut);
        RepaintHost();
        await Task.Delay(100);

        using Bitmap beforePanImage = CaptureWindowContent();
        MapFillMetrics beforePan = MeasureMapFill(beforePanImage);

        Activate();
        BringToFront();
        if (GetForegroundWindow() != Handle)
        {
            _ = SetForegroundWindow(Handle);
            Stopwatch foregroundWait = Stopwatch.StartNew();
            // Reserve 20 seconds for the rest of the run while respecting the configured budget.
            TimeSpan foregroundTimeout = TimeSpan.FromSeconds(
                Math.Min(45, Math.Max(5, _options.TimeoutSeconds - 20)));
            while (GetForegroundWindow() != Handle &&
                   foregroundWait.Elapsed < foregroundTimeout)
            {
                await Task.Delay(100);
            }
        }
        if (GetForegroundWindow() != Handle)
        {
            return new CheckOutcome(
                $"Skipped: Windows did not grant foreground activation for " +
                $"global keyboard and mouse input checks " +
                $"(host=0x{Handle.ToInt64():x}, " +
                $"foreground=0x{GetForegroundWindow().ToInt64():x}).",
                Skipped: true);
        }

        Stopwatch focusWait = Stopwatch.StartNew();
        while ((!host.Focus() || !host.Focused) &&
               focusWait.Elapsed < TimeSpan.FromSeconds(2))
        {
            Application.DoEvents();
            await Task.Delay(50);
        }
        if (!host.Focused)
        {
            return new CheckOutcome(
                "Skipped: The ActiveX host could not receive focus for the global input checks.",
                Skipped: true);
        }

        Point start = new(host.Width / 2, host.Height / 2);
        Point end = new(start.X + 36, start.Y + 24);
        await MovePointerAsync(host, start);
        IntPtr zoomOutCursor = GetVisibleCursorHandle();
        bool spaceDown = false;
        bool mouseDown = false;
        try
        {
            InjectSpaceKey(keyUp: false);
            spaceDown = true;
            await WaitForInputDispatchAsync();
            await MovePointerAsync(host, new Point(start.X + 2, start.Y));
            await MovePointerAsync(host, start);

            IntPtr panCursor = GetVisibleCursorHandle();
            if (panCursor == zoomOutCursor)
            {
                throw new InvalidOperationException(
                    "Space did not change the visible cursor from the selected ZoomOut mode to Pan.");
            }

            InjectLeftMouseButton(buttonDown: true);
            mouseDown = true;
            await WaitForInputDispatchAsync();
            await MovePointerAsync(host, end);

            IntPtr draggingCursor = GetVisibleCursorHandle();
            if (draggingCursor == panCursor)
            {
                throw new InvalidOperationException(
                    "A Space-pan drag did not show the closed-hand cursor.");
            }

            InjectLeftMouseButton(buttonDown: false);
            mouseDown = false;
            await WaitForInputDispatchAsync();
            if (GetVisibleCursorHandle() != panCursor)
            {
                throw new InvalidOperationException(
                    "Releasing the mouse button did not restore the open-hand Pan cursor.");
            }

            using Bitmap afterPanImage = CaptureWindowContent();
            MapFillMetrics afterPan = MeasureMapFill(afterPanImage);
            if (Math.Abs(afterPan.CenterX - beforePan.CenterX) < 8.0 &&
                Math.Abs(afterPan.CenterY - beforePan.CenterY) < 8.0)
            {
                throw new InvalidOperationException(
                    "A Space-held mouse drag did not move the rendered map.");
            }

            InjectSpaceKey(keyUp: true);
            spaceDown = false;
            await WaitForInputDispatchAsync();
            if (GetVisibleCursorHandle() != zoomOutCursor ||
                (int)automation.MouseMode != (int)HostMouseMode.ZoomOut)
            {
                throw new InvalidOperationException(
                    "Releasing Space did not restore the selected ZoomOut mode and cursor.");
            }

            SelectMouseModeFromToolbar(HostMouseMode.ZoomOut);
            await MovePointerAsync(host, start);
            InjectLeftMouseButton(buttonDown: true);
            mouseDown = true;
            await WaitForInputDispatchAsync();
            InjectLeftMouseButton(buttonDown: false);
            mouseDown = false;
            await WaitForInputDispatchAsync();
            RepaintHost();
            await Task.Delay(100);

            using Bitmap afterZoomOutImage = CaptureWindowContent();
            MapFillMetrics afterZoomOut = MeasureMapFill(afterZoomOutImage);
            if (afterZoomOut.PixelCount >= afterPan.PixelCount)
            {
                throw new InvalidOperationException(
                    $"A click in the selected ZoomOut mode did not reduce the rendered map area " +
                    $"({afterPan.PixelCount} before, {afterZoomOut.PixelCount} after).");
            }

            automation.FitToMap();
            RepaintHost();
            await Task.Delay(100);
            using Bitmap beforeZoomInImage = CaptureWindowContent();
            MapFillMetrics beforeZoomIn = MeasureMapFill(beforeZoomInImage);
            SelectMouseModeFromToolbar(HostMouseMode.ZoomIn);
            await MovePointerAsync(host, new Point(start.X + 4, start.Y));
            await MovePointerAsync(host, start);
            InjectLeftMouseButton(buttonDown: true);
            mouseDown = true;
            await WaitForInputDispatchAsync();
            InjectLeftMouseButton(buttonDown: false);
            mouseDown = false;
            await WaitForInputDispatchAsync();
            RepaintHost();
            await Task.Delay(100);

            using Bitmap afterZoomInImage = CaptureWindowContent();
            MapFillMetrics afterZoomIn = MeasureMapFill(afterZoomInImage);
            if (afterZoomIn.PixelCount <= beforeZoomIn.PixelCount)
            {
                throw new InvalidOperationException(
                    $"A click in the selected ZoomIn mode did not increase the rendered map area " +
                    $"({beforeZoomIn.PixelCount} before, {afterZoomIn.PixelCount} after).");
            }
        }
        finally
        {
            if (mouseDown)
            {
                InjectLeftMouseButton(buttonDown: false);
                await WaitForInputDispatchAsync();
            }
            if (spaceDown)
            {
                InjectSpaceKey(keyUp: true);
                await WaitForInputDispatchAsync();
            }
        }
        return new CheckOutcome("Passed.", Skipped: false);
    }

    private async Task MovePointerAsync(ActiveXHostControl host, Point clientPoint)
    {
        Point screenPoint = host.PointToScreen(clientPoint);
        if (!SetCursorPos(screenPoint.X, screenPoint.Y))
        {
            throw new InvalidOperationException(
                "The test host could not move the pointer over the ActiveX control.");
        }
        await WaitForInputDispatchAsync();
    }

    private static async Task WaitForInputDispatchAsync()
    {
        await Task.Delay(80);
    }

    private static void InjectSpaceKey(bool keyUp)
    {
        keybd_event(
            VirtualKeySpace,
            0,
            keyUp ? KeyEventKeyUp : 0,
            UIntPtr.Zero);
    }

    private static void InjectLeftMouseButton(bool buttonDown)
    {
        mouse_event(
            buttonDown ? MouseEventLeftDown : MouseEventLeftUp,
            0,
            0,
            0,
            UIntPtr.Zero);
    }

    private void VerifyClearAndReload()
    {
        dynamic automation = GetAutomation();
        int previousLayerCount = (int)automation.LayerCount;
        if (previousLayerCount == 0)
        {
            throw new InvalidOperationException(
                "Expected a loaded layer before verifying clear and reload.");
        }
        long previousLayerId =
            (long)automation.GetLayerId(previousLayerCount - 1);
        ClearLoadedLayers();
        List<string> warnings = [];
        long reloadedLayerId = AddVectorDataset(TestDatasetPath, warnings);
        if (warnings.Count > 0)
        {
            throw new InvalidOperationException(string.Join(Environment.NewLine, warnings));
        }

        FlushLayerControlEvents();
        if (reloadedLayerId <= previousLayerId ||
            (long)automation.GetLayerFeatureCount(reloadedLayerId) != 2 ||
            (int)automation.LayerCount != 1 ||
            (long)automation.FeatureCount != 2 ||
            _layerControl.DisplayedLayers.Count != 1)
        {
            throw new InvalidOperationException(
                "Reloading after clearing did not create a new stable layer with the expected feature count.");
        }
    }

    private void VerifyEmptyMapNavigation()
    {
        ClearLoadedLayers();
        VerifyNavigation(
            automation =>
            {
                automation.FitToMap();
                automation.ZoomIn(ZoomStep);
                automation.ZoomOut(ZoomStep);
                automation.Pan(1.0, -1.0);
                automation.ZoomAt(0.0, 0.0, ZoomStep);
            },
            expectedLayerCount: 0,
            expectedFeatureCount: 0);
    }

    private dynamic GetAutomation()
    {
        if (_host?.AutomationObject is not object automationObject)
        {
            throw new InvalidOperationException("The ActiveX automation object is unavailable.");
        }

        return automationObject;
    }

    private void ApplyMouseMode(HostMouseMode mode)
    {
        dynamic automation = GetAutomation();
        automation.MouseMode = (int)mode;
        _selectedMouseMode = mode;
        _panModeButton.Checked = mode == HostMouseMode.Pan;
        _zoomInModeButton.Checked = mode == HostMouseMode.ZoomIn;
        _zoomOutModeButton.Checked = mode == HostMouseMode.ZoomOut;
    }

    private void RequestMouseModeChange(HostMouseMode mode)
    {
        try
        {
            LogHostDiagnostic($"Selecting mouse mode '{mode}'.");
            ApplyMouseMode(mode);
        }
        catch (Exception exception)
        {
            if (_options.Automated)
            {
                throw;
            }

            ShowOperationError(exception);
        }
    }

    private void SelectMouseModeFromToolbar(HostMouseMode mode)
    {
        ToolStripButton button = mode switch
        {
            HostMouseMode.Pan => _panModeButton,
            HostMouseMode.ZoomIn => _zoomInModeButton,
            HostMouseMode.ZoomOut => _zoomOutModeButton,
            _ => throw new ArgumentOutOfRangeException(nameof(mode))
        };
        button.PerformClick();
        VerifyMouseModeSelection(mode);
    }

    private void VerifyMouseModeSelection(HostMouseMode expectedMode)
    {
        dynamic automation = GetAutomation();
        int actualMode = (int)automation.MouseMode;
        if (actualMode != (int)expectedMode ||
            _selectedMouseMode != expectedMode ||
            _panModeButton.Checked != (expectedMode == HostMouseMode.Pan) ||
            _zoomInModeButton.Checked != (expectedMode == HostMouseMode.ZoomIn) ||
            _zoomOutModeButton.Checked != (expectedMode == HostMouseMode.ZoomOut))
        {
            throw new InvalidOperationException(
                $"Expected {expectedMode} but the control reported {actualMode}, " +
                $"the host tracked {_selectedMouseMode}, and the buttons read " +
                $"Pan={_panModeButton.Checked}, ZoomIn={_zoomInModeButton.Checked}, " +
                $"ZoomOut={_zoomOutModeButton.Checked}.");
        }
    }

    private void VerifyNavigation(
        Action<dynamic> operation,
        int expectedLayerCount = -1,
        long expectedFeatureCount = -1)
    {
        expectedLayerCount = expectedLayerCount < 0
            ? GeometryDatasetPaths.Length
            : expectedLayerCount;
        expectedFeatureCount = expectedFeatureCount < 0
            ? GeometryFeatureCount
            : expectedFeatureCount;
        dynamic automation = GetAutomation();
        operation(automation);
        RepaintHost();
        RefreshStatus();
        VerifyLayerTotals(expectedLayerCount, expectedFeatureCount);
    }

    private void VerifyLayerTotals(int expectedLayerCount, long expectedFeatureCount)
    {
        dynamic automation = GetAutomation();
        if ((int)automation.LayerCount != expectedLayerCount ||
            (long)automation.FeatureCount != expectedFeatureCount ||
            (bool)automation.LayerLoaded != (expectedLayerCount > 0))
        {
            throw new InvalidOperationException(
                $"Expected {expectedLayerCount} layers and {expectedFeatureCount} features after the operation.");
        }
    }

    private static void ExpectComFailure(
        Action operation,
        int expectedHResult,
        string operationName,
        int? alternateHResult = null)
    {
        try
        {
            operation();
        }
        catch (Exception exception)
        {
            Exception failure = exception.GetBaseException();
            if (failure is not COMException and not ArgumentException)
            {
                throw new InvalidOperationException(
                    $"The {operationName} threw {failure.GetType().Name}: {failure.Message}");
            }

            if (failure.HResult == expectedHResult ||
                failure.HResult == alternateHResult)
            {
                return;
            }

            throw new InvalidOperationException(
                $"The {operationName} returned HRESULT 0x{failure.HResult:x8}, expected 0x{expectedHResult:x8}" +
                (alternateHResult.HasValue ? $" or 0x{alternateHResult:x8}." : ".") +
                $" COM error: {failure.Message}");
        }

        throw new InvalidOperationException($"The {operationName} unexpectedly succeeded.");
    }

    private async Task VerifyInteractiveLoadStatusAsync()
    {
        ClearLoadedLayers();
        dynamic automation = GetAutomation();
        string previousPreference = automation.RenderingBackendPreference;
        try
        {
            automation.RenderingBackendPreference = "GDI";
            if (await LoadDatasetsInteractivelyAsync([TestDatasetPath]) is { } failure)
            {
                throw new InvalidOperationException(failure);
            }
            FlushLayerControlEvents();
            if ((int)automation.LayerCount != 1 ||
                _layerControl.DisplayedLayers.Count != 1 ||
                _backendLabel.Text != "Backend: GDI" ||
                _renderingStatusLabel.Text != $"Rendering: {(string)automation.RenderingStatus}")
            {
                throw new InvalidOperationException(
                    "Interactive loading did not report the current frame's rendering status.");
            }
        }
        finally
        {
            automation.RenderingBackendPreference = previousPreference;
            ClearLoadedLayers();
        }
    }

    private void ZoomToSelectedLayer()
    {
        if (_layerControl.SelectedLayer is not MapLayer layer)
        {
            _renderingStatusLabel.Text = "Rendering: select a layer first.";
            return;
        }

        RunNavigation(automation => automation.ZoomToLayer(layer.Id));
    }

    private void PanMap(double directionX, double directionY)
    {
        double step = (double)_panStep.Value;
        RunNavigation(automation => automation.Pan(directionX * step, directionY * step));
    }

    private void RunNavigation(Action<dynamic> operation)
    {
        try
        {
            LogHostDiagnostic("Running map navigation operation.");
            if (_host?.AutomationObject is not object automationObject)
            {
                throw new InvalidOperationException("The ActiveX automation object is unavailable.");
            }

            dynamic automation = automationObject;
            operation(automation);
            RepaintHost();
            RefreshStatus();
        }
        catch (Exception exception)
        {
            ShowOperationError(exception);
        }
    }

    private void RefreshStatus()
    {
        if (_host?.AutomationObject is not object automationObject)
        {
            _coreStatusLabel.Text = "Core: inactive";
            _layerCountLabel.Text = "Layers: 0";
            _featureCountLabel.Text = "Features: unavailable";
            _epsgLabel.Text = "EPSG: -";
            _backendLabel.Text = "Backend: unavailable";
            _renderingStatusLabel.Text = "Rendering: control is not active.";
            return;
        }

        dynamic automation = automationObject;
        _coreStatusLabel.Text = (bool)automation.CoreInitialized
            ? "Core: initialized"
            : "Core: not initialized";
        _layerCountLabel.Text = $"Layers: {(int)automation.LayerCount}";
        _featureCountLabel.Text = $"Features: {(long)automation.FeatureCount}";
        var projection = (IMapWinGISControlProjection)automationObject;
        _epsgLabel.Text = projection.MapEpsg >= 0
            ? $"EPSG: {projection.MapEpsg}"
            : "EPSG: -";
        _backendLabel.Text = $"Backend: {(string)automation.RenderingBackend}";
        _renderingStatusLabel.Text = $"Rendering: {(string)automation.RenderingStatus}";
    }

    private void ShowOperationError(Exception exception)
    {
        string message = ExplainOperationFailure(exception);
        LogHostDiagnostic($"Operation failed: {message}");
        _renderingStatusLabel.Text = $"Rendering: {message}";
        MessageBox.Show(
            this,
            message,
            "MapWinGIS ActiveX Test Host",
            MessageBoxButtons.OK,
            MessageBoxIcon.Error);
    }

    private void OnLayerControlError(
        object? sender,
        LayerControlErrorEventArgs eventArgs)
    {
        string message = ExplainOperationFailure(eventArgs.Exception);
        LogHostDiagnostic($"Layer control operation failed: {message}");
        _renderingStatusLabel.Text = $"Rendering: {message}";
        if (!_options.Automated)
        {
            MessageBox.Show(
                this,
                message,
                "Layer operation failed",
                MessageBoxButtons.OK,
                MessageBoxIcon.Error);
        }
    }

    private void AddToolButton(
        ToolStrip toolbar,
        string text,
        Action action,
        string? toolTip = null)
    {
        var button = new ToolStripButton(text)
        {
            ToolTipText = toolTip ?? text,
            DisplayStyle = ToolStripItemDisplayStyle.Text
        };
        button.Click += (_, _) =>
        {
            LogHostDiagnostic($"Toolbar action: {text}.");
            action();
        };
        toolbar.Items.Add(button);
    }

    private ToolStripButton AddMouseModeButton(
        ToolStrip toolbar,
        string text,
        HostMouseMode mode)
    {
        var button = new ToolStripButton(text)
        {
            ToolTipText = $"Use {text} mode when clicking the map.",
            DisplayStyle = ToolStripItemDisplayStyle.Text
        };
        button.Click += (_, _) => RequestMouseModeChange(mode);
        toolbar.Items.Add(button);
        return button;
    }

    private void EnableDatasetDrop(Control control)
    {
        control.AllowDrop = true;
        control.DragEnter += (_, eventArgs) =>
        {
            eventArgs.Effect = eventArgs.Data?.GetDataPresent(DataFormats.FileDrop) == true
                ? DragDropEffects.Copy
                : DragDropEffects.None;
        };
        control.DragDrop += (_, eventArgs) =>
        {
            if (eventArgs.Data?.GetData(DataFormats.FileDrop) is string[] paths)
            {
                string[] droppedPaths = paths.ToArray();
                LogHostDiagnostic(
                    $"Dropped {droppedPaths.Length} vector dataset(s) onto the host.");
                // Return from the OLE drop before loading or showing a modal dialog.
                BeginInvoke(new Action(
                    async () => await LoadDatasetsInteractivelyAsync(
                        droppedPaths)));
            }
        };
    }

    private void VerifyCoreInitialized(string activation)
    {
        if (!ReadCoreInitialized())
        {
            throw new InvalidOperationException(
                $"The ActiveX control reported CoreInitialized=false after {activation}.");
        }
    }

    private void VerifyProjectionAutomation()
    {
        if (_host?.AutomationObject is not object automationObject)
        {
            throw new InvalidOperationException(
                "The ActiveX automation object is unavailable.");
        }

        var projection = (IMapWinGISControlProjection)automationObject;
        dynamic automation = automationObject;
        long layerId = (long)automation.GetLayerId(0);
        projection.ProbeVectorProjection(
            TestDatasetPath,
            out int probedEpsg,
            out string probedWkt,
            out bool matchesMapProjection);
        if (probedEpsg != 28992)
            throw new InvalidOperationException($"ProbeVectorProjection returned EPSG:{probedEpsg}.");
        if (string.IsNullOrWhiteSpace(probedWkt))
            throw new InvalidOperationException("ProbeVectorProjection returned no WKT.");
        if (!matchesMapProjection)
            throw new InvalidOperationException("ProbeVectorProjection did not match the map CRS.");
        if (projection.MapEpsg != 28992)
            throw new InvalidOperationException($"MapEpsg returned EPSG:{projection.MapEpsg}.");
        if (projection.LayerEpsg(layerId) != 28992)
            throw new InvalidOperationException($"LayerEpsg returned EPSG:{projection.LayerEpsg(layerId)}.");
        if (projection.LayerDisplayEpsg(layerId) != -1)
            throw new InvalidOperationException("A non-reprojected layer reported a display EPSG.");
        if (string.IsNullOrWhiteSpace(projection.MapProjection))
            throw new InvalidOperationException("MapProjection returned no WKT.");
        if (string.IsNullOrWhiteSpace(projection.LayerProjection(layerId)))
            throw new InvalidOperationException("LayerProjection returned no source WKT.");
        if (!string.IsNullOrWhiteSpace(projection.LayerDisplayProjection(layerId)))
            throw new InvalidOperationException("A non-reprojected layer reported display WKT.");
        if (_epsgLabel.Text != "EPSG: 28992")
            throw new InvalidOperationException($"The EPSG label was '{_epsgLabel.Text}'.");
    }

    private void VerifyRenderingBackendsWhereSupported()
    {
        dynamic automation = GetAutomation();
        string previousPreference = automation.RenderingBackendPreference;
        try
        {
            automation.RenderingBackendPreference = "GDI";
            RepaintHost();

            string activeBackend = automation.RenderingBackend;
            string renderingStatus = automation.RenderingStatus;
            if (activeBackend != "GDI" ||
                renderingStatus != "GDI was selected by the rendering preference.")
            {
                throw new InvalidOperationException(
                    $"The requested CPU backend was not reported. Backend='{activeBackend}', status='{renderingStatus}'.");
            }

            VerifyMapPixels();

            automation.RenderingBackendPreference = "OpenGL";
            RepaintHost();
            string requestedBackend = automation.RenderingBackend;
            if (requestedBackend is not "GDI" and not "OpenGL")
            {
                throw new InvalidOperationException(
                    $"The control reported an unknown rendering backend '{requestedBackend}'.");
            }
            VerifyMapPixels();
        }
        finally
        {
            automation.RenderingBackendPreference = previousPreference;
            RepaintHost();
        }
    }

    private async Task VerifyGdalEventSinksAsync()
    {
        if (_host?.AutomationObject is not object automationObject)
        {
            throw new InvalidOperationException("The ActiveX automation object is unavailable.");
        }

        GdalOperationResult result = await GdalOperationClient.ConvertRasterAsync(
            automationObject,
            TestRasterPath,
            TestRasterOutputPath,
            progress: null,
            CancellationToken.None);

        if (!result.Succeeded || result.Cancelled || !File.Exists(TestRasterOutputPath))
        {
            throw new InvalidOperationException(
                $"The GDAL raster conversion did not complete successfully. {result.Diagnostics}");
        }
        if (result.OperationId <= 0 ||
            result.CompletedOperationId != result.OperationId)
        {
            throw new InvalidOperationException(
                "The GDAL completion event did not report the operation ID returned by BeginGdalOperation.");
        }
        if (!result.ProgressEvents.Any(notification =>
                notification.OperationId == result.OperationId &&
                double.IsFinite(notification.Progress) &&
                notification.Progress is >= 0.0 and <= 1.0 &&
                notification.Message is not null))
        {
            throw new InvalidOperationException(
                "The GDAL progress event did not report valid operation arguments.");
        }
    }

    private void RepaintHost()
    {
        if (_awaitingFirstPaint)
        {
            var paintWatch = Stopwatch.StartNew();
            _host?.Invalidate(true);
            _host?.Update();
            paintWatch.Stop();
            _firstPaintMilliseconds = paintWatch.Elapsed.TotalMilliseconds;
            _awaitingFirstPaint = false;
            UpdateTimingLabel();
            return;
        }
        _host?.Invalidate(true);
        _host?.Update();
    }

    private void UpdateTimingLabel()
    {
        string load = _lastLoadMilliseconds is { } loadMs ? $"{loadMs:0.0} ms" : "-";
        string firstFrame = _firstPaintMilliseconds is { } paintMs ? $"{paintMs:0.0} ms" : "-";
        _timingLabel.Text = $"Last load: {load} | First frame: {firstFrame}";
    }

    private void VerifyResize()
    {
        if (_host is null)
        {
            throw new InvalidOperationException("The ActiveX control has not been created.");
        }

        int initialWidth = _host.Width;
        int initialHeight = _host.Height;
        ClientSize = new Size(
            ClientSize.Width + 120,
            ClientSize.Height + 80);
        PerformLayout();
        Application.DoEvents();

        if (_host.Bounds != _surfacePanel.ClientRectangle ||
            _host.Width <= initialWidth ||
            _host.Height <= initialHeight)
        {
            throw new InvalidOperationException(
                $"The hosted surface did not follow the resized panel. Control={_host.Bounds}, panel={_surfacePanel.ClientRectangle}.");
        }
    }

    private async Task VerifyRepaintAsync()
    {
        if (_host is null)
        {
            throw new InvalidOperationException("The ActiveX control has not been created.");
        }

        _host.Invalidate(true);
        _surfacePanel.Invalidate();
        _host.Update();
        _surfacePanel.Update();
        await Task.Delay(150);
        Application.DoEvents();
        VerifyMapPixels();
    }

    private void VerifyMapPixels()
    {
        if (_host is null)
        {
            throw new InvalidOperationException("The ActiveX control has not been created.");
        }

        uint background = GetSysColor(ColorWindow);
        using Bitmap windowImage = CaptureWindowContent();
        VerifyPaintPixel(
            windowImage,
            _host.PointToScreen(new Point(_host.Width / 5, _host.Height / 2)),
            ColorToColorRef(MapFillColor),
            "first polygon");
        VerifyPaintPixel(
            windowImage,
            _host.PointToScreen(new Point(_host.Width / 2, _host.Height / 2)),
            background,
            "empty space between polygons");
        VerifyPaintPixel(
            windowImage,
            _host.PointToScreen(new Point(_host.Width * 4 / 5, _host.Height / 2)),
            ColorToColorRef(MapFillColor),
            "second polygon");
    }

    private MapFillMetrics MeasureMapFill(Bitmap windowImage)
    {
        ActiveXHostControl host = _host ??
            throw new InvalidOperationException("The ActiveX control has not been created.");
        Point captureOrigin = (Point)windowImage.Tag!;
        Point hostOrigin = host.PointToScreen(Point.Empty);
        var hostBounds = new Rectangle(
            hostOrigin.X - captureOrigin.X,
            hostOrigin.Y - captureOrigin.Y,
            host.ClientSize.Width,
            host.ClientSize.Height);
        Rectangle sampleBounds = Rectangle.Intersect(
            hostBounds,
            new Rectangle(0, 0, windowImage.Width, windowImage.Height));
        uint fillColor = ColorToColorRef(MapFillColor);
        long pixelCount = 0;
        long sumX = 0;
        long sumY = 0;
        for (int y = sampleBounds.Top; y < sampleBounds.Bottom; y++)
        {
            for (int x = sampleBounds.Left; x < sampleBounds.Right; x++)
            {
                if (ColorToColorRef(windowImage.GetPixel(x, y)) != fillColor)
                {
                    continue;
                }

                pixelCount++;
                sumX += x - hostBounds.Left;
                sumY += y - hostBounds.Top;
            }
        }

        if (pixelCount == 0)
        {
            throw new InvalidOperationException(
                "The host capture contains no filled map pixels for interaction checks.");
        }

        return new MapFillMetrics(
            pixelCount,
            (double)sumX / pixelCount,
            (double)sumY / pixelCount);
    }

    private Rectangle GetHostSampleBounds(double mapX, double mapY, int radius)
    {
        ActiveXHostControl host = _host ??
            throw new InvalidOperationException("The ActiveX control has not been created.");
        const double extentMinX = 0.0;
        const double extentMaxX = 4.0;
        const double extentMinY = 0.0;
        const double extentMaxY = 2.0;
        const double defaultPadding = 12.0;
        double availableWidth = Math.Max(1.0, host.ClientSize.Width - 2.0 * defaultPadding);
        double availableHeight = Math.Max(1.0, host.ClientSize.Height - 2.0 * defaultPadding);
        double resolution = Math.Max(
            (extentMaxX - extentMinX) / availableWidth,
            (extentMaxY - extentMinY) / availableHeight);
        double centerX = (extentMinX + extentMaxX) / 2.0;
        double centerY = (extentMinY + extentMaxY) / 2.0;
        double pixelX = host.ClientSize.Width / 2.0 + (mapX - centerX) / resolution;
        double pixelY = host.ClientSize.Height / 2.0 - (mapY - centerY) / resolution;
        return Rectangle.FromLTRB(
            (int)Math.Floor(pixelX - radius),
            (int)Math.Floor(pixelY - radius),
            (int)Math.Ceiling(pixelX + radius),
            (int)Math.Ceiling(pixelY + radius));
    }

    private RenderColorMetrics MeasureRenderedColors(Rectangle? hostSampleBounds = null)
    {
        ActiveXHostControl host = _host ??
            throw new InvalidOperationException("The ActiveX control has not been created.");
        using Bitmap windowImage = CaptureWindowContent();
        Point captureOrigin = (Point)windowImage.Tag!;
        Point hostOrigin = host.PointToScreen(Point.Empty);
        Rectangle hostBounds = new(
            hostOrigin.X - captureOrigin.X,
            hostOrigin.Y - captureOrigin.Y,
            host.ClientSize.Width,
            host.ClientSize.Height);
        Rectangle relativeSampleBounds = hostSampleBounds ??
            new Rectangle(Point.Empty, host.ClientSize);
        Rectangle captureSampleBounds = new(
            hostBounds.Left + relativeSampleBounds.Left,
            hostBounds.Top + relativeSampleBounds.Top,
            relativeSampleBounds.Width,
            relativeSampleBounds.Height);
        Rectangle sampleBounds = Rectangle.Intersect(
            captureSampleBounds,
            new Rectangle(0, 0, windowImage.Width, windowImage.Height));
        uint fillColor = ColorToColorRef(MapFillColor);
        uint outlineColor = ColorToColorRef(MapOutlineColor);
        long fillPixelCount = 0;
        long outlinePixelCount = 0;
        if (sampleBounds.IsEmpty)
        {
            return new RenderColorMetrics(fillPixelCount, outlinePixelCount);
        }

        BitmapData bitmapData = windowImage.LockBits(
            sampleBounds,
            ImageLockMode.ReadOnly,
            PixelFormat.Format32bppArgb);
        try
        {
            byte[] row = new byte[bitmapData.Width * 4];
            for (int y = 0; y < bitmapData.Height; y++)
            {
                Marshal.Copy(
                    IntPtr.Add(bitmapData.Scan0, y * bitmapData.Stride),
                    row,
                    0,
                    row.Length);
                for (int offset = 0; offset < row.Length; offset += 4)
                {
                    uint color =
                        (uint)(row[offset + 2] |
                            row[offset + 1] << 8 |
                            row[offset] << 16);
                    if (color == fillColor)
                    {
                        fillPixelCount++;
                    }
                    if (color == outlineColor)
                    {
                        outlinePixelCount++;
                    }
                }
            }
        }
        finally
        {
            windowImage.UnlockBits(bitmapData);
        }

        return new RenderColorMetrics(fillPixelCount, outlinePixelCount);
    }

    private RenderColorMetrics WaitForRenderedColors(
        Func<RenderColorMetrics, bool> isExpectedFrame)
    {
        Stopwatch deadline = Stopwatch.StartNew();
        RenderColorMetrics? lastMetrics = null;
        do
        {
            RepaintHost();
            Application.DoEvents();
            RenderColorMetrics metrics = MeasureRenderedColors();
            lastMetrics = metrics;
            if (isExpectedFrame(metrics))
            {
                return metrics;
            }
            Thread.Sleep(25);
        }
        while (deadline.Elapsed < TimeSpan.FromSeconds(2));

        return lastMetrics ??
            throw new InvalidOperationException("The host could not capture a rendered frame.");
    }

    // Sampling the screen DC reads whatever is on top at that position, so another
    // window or a lost foreground race made the check fail although the control had
    // painted correctly. PrintWindow with PW_RENDERFULLCONTENT reads this window's own
    // composed content, including child windows and OpenGL output, regardless of z-order.
    private Bitmap CaptureWindowContent()
    {
        if (!GetWindowRect(Handle, out NativeRect windowRect))
        {
            throw new InvalidOperationException("Could not read the host window bounds.");
        }

        var image = new Bitmap(
            windowRect.Right - windowRect.Left,
            windowRect.Bottom - windowRect.Top);
        try
        {
            using (Graphics graphics = Graphics.FromImage(image))
            {
                IntPtr dc = graphics.GetHdc();
                try
                {
                    if (!PrintWindow(Handle, dc, PrintWindowRenderFullContent))
                    {
                        throw new InvalidOperationException(
                            "Could not capture the rendered content of the host window.");
                    }
                }
                finally
                {
                    graphics.ReleaseHdc(dc);
                }
            }

            image.Tag = new Point(windowRect.Left, windowRect.Top);
            return image;
        }
        catch
        {
            image.Dispose();
            throw;
        }
    }

    private static void VerifyPaintPixel(
        Bitmap windowImage,
        Point screenPoint,
        uint expected,
        string location)
    {
        var origin = (Point)windowImage.Tag!;
        int x = screenPoint.X - origin.X;
        int y = screenPoint.Y - origin.Y;
        if (x < 0 || y < 0 || x >= windowImage.Width || y >= windowImage.Height)
        {
            throw new InvalidOperationException(
                $"The {location} sample point lies outside the captured host window.");
        }

        uint actual = ColorToColorRef(windowImage.GetPixel(x, y));
        if (actual != expected)
        {
            throw new InvalidOperationException(
                $"Expected color 0x{expected:x6} at the {location} of the control, got 0x{actual:x6}.");
        }
    }

    private void VerifyDispose()
    {
        DisposeHostedControl();
        if (_host is not null ||
            _surfacePanel.Controls.Count != 0 ||
            _layerControl.DisplayedLayers.Count != 0)
        {
            throw new InvalidOperationException("The hosted control was not disposed.");
        }
    }

    private void DisposeHostedControl()
    {
        if (_host is null)
        {
            return;
        }

        ActiveXHostControl host = _host;
        DrainDiagnostics();
        LogHostDiagnostic("Disposing the ActiveX control.");
        _layerControl.Map = null;
        _host = null;
        _surfacePanel.Controls.Remove(host);
        host.Dispose();
        Application.DoEvents();
        RefreshStatus();
    }

    private void RecordCheck(string name, Action action)
    {
        try
        {
            action();
            AddResult(name, true, "Passed.");
        }
        catch (Exception exception)
        {
            AddResult(name, false, ExplainFailure(exception));
            throw;
        }
    }

    private void RecordMeasurementCheck(string name, Func<string> action)
    {
        try
        {
            string details = action();
            AddResult(name, true, details);
        }
        catch (Exception exception)
        {
            AddResult(name, false, ExplainFailure(exception));
            throw;
        }
    }

    private async Task RecordCheckAsync(string name, Func<Task> action)
    {
        try
        {
            await action();
            AddResult(name, true, "Passed.");
        }
        catch (Exception exception)
        {
            AddResult(name, false, ExplainFailure(exception));
            throw;
        }
    }

    private async Task RecordActionCheckAsync(
        string name,
        Func<Task<CheckOutcome>> action)
    {
        try
        {
            CheckOutcome outcome = await action();
            AddResult(
                name,
                !outcome.Skipped,
                outcome.Details,
                outcome.Skipped);
        }
        catch (Exception exception)
        {
            AddResult(name, false, ExplainFailure(exception));
            throw;
        }
    }

    private void AddResult(
        string name,
        bool passed,
        string details,
        bool skipped = false)
    {
        lock (_resultsLock)
        {
            _results.Add(new CheckResult(name, passed, details, skipped));
        }
        SaveResults();
    }

    private void LogHostDiagnostic(string message)
    {
        AppendDiagnostic("Host", message);
    }

    private void AppendDiagnostic(string source, string message)
    {
        if (_diagnosticLog.IsDisposed || string.IsNullOrEmpty(message))
        {
            return;
        }
        Action append = () =>
        {
            if (_diagnosticLog.TextLength > 500_000)
            {
                var previousStart = _diagnosticLog.SelectionStart;
                var previousLength = _diagnosticLog.SelectionLength;
                var wasAtEnd =
                    previousStart + previousLength >= _diagnosticLog.TextLength;
                var removed = _diagnosticLog.TextLength - 350_000;
                _diagnosticLog.Select(0, removed);
                _diagnosticLog.SelectedText = string.Empty;
                if (wasAtEnd)
                {
                    _diagnosticLog.SelectionStart = _diagnosticLog.TextLength;
                    _diagnosticLog.ScrollToCaret();
                }
                else
                {
                    var selectionStart = Math.Max(0, previousStart - removed);
                    var selectionLength = Math.Min(
                        previousLength,
                        _diagnosticLog.TextLength - selectionStart);
                    _diagnosticLog.Select(selectionStart, selectionLength);
                }
            }
            _diagnosticLog.AppendText(
                $"{DateTime.Now:HH:mm:ss.fff} [{source}] {message}{Environment.NewLine}");
        };
        if (_diagnosticLog.InvokeRequired)
        {
            _diagnosticLog.BeginInvoke(append);
        }
        else
        {
            append();
        }
    }

    private void DrainDiagnostics()
    {
        if (_host?.AutomationObject is not object automationObject)
        {
            return;
        }
        try
        {
            var diagnostics =
                (IMapWinGISControlDiagnostics)automationObject;
            foreach (string message in diagnostics.DrainDiagnosticMessages() ?? [])
            {
                AppendDiagnostic("Native", message);
            }
            _diagnosticInterfaceErrorLogged = false;
        }
        catch (Exception exception)
        {
            if (!_diagnosticInterfaceErrorLogged)
            {
                LogHostDiagnostic(
                    $"Could not read native diagnostics: {ExplainOperationFailure(exception)}");
                _diagnosticInterfaceErrorLogged = true;
            }
        }
    }

    private void ClearDiagnostics()
    {
        _diagnosticLog.Clear();
        if (_host?.AutomationObject is object automationObject)
        {
            try
            {
                ((IMapWinGISControlDiagnostics)automationObject)
                    .ClearDiagnosticMessages();
            }
            catch (Exception exception)
            {
                LogHostDiagnostic(
                    $"Could not clear native diagnostics: {ExplainOperationFailure(exception)}");
            }
        }
        LogHostDiagnostic("Cleared the debug log.");
    }

    private void SaveResults()
    {
        lock (_reportLock)
        {
            List<CheckResult> snapshot;
            lock (_resultsLock)
            {
                snapshot = [.. _results];
            }

            try
            {
                string? directory = Path.GetDirectoryName(_options.ResultsPath);
                if (!string.IsNullOrEmpty(directory))
                {
                    Directory.CreateDirectory(directory);
                }

                File.WriteAllText(
                    _options.ResultsPath,
                    JsonSerializer.Serialize(
                        new TestReport(_options.Automated, ExitCode, snapshot),
                        new JsonSerializerOptions { WriteIndented = true }));
            }
            catch (Exception exception)
            {
                _reportWriteError ??= exception;
                System.Diagnostics.Debug.WriteLine(
                    $"Could not write the test report '{_options.ResultsPath}': {exception}");
            }
        }
    }

    private static string ExplainFailure(Exception exception)
    {
        Exception cause = exception;
        while (cause.InnerException is not null)
        {
            cause = cause.InnerException;
        }

        if (cause is FileNotFoundException)
        {
            return $"Missing file: {cause.Message}";
        }

        if (cause is BadImageFormatException ||
            cause.HResult == unchecked((int)0x8007000b))
        {
            return $"Architecture mismatch: {cause.Message}";
        }

        if (cause is COMException comException)
        {
            return comException.HResult switch
            {
                unchecked((int)0x80040154) =>
                    "The control is not available through the host manifest. Check the OCX CLSID and typelib entries in app.manifest.",
                unchecked((int)0x8007007e) =>
                    "A native control dependency is missing. Rebuild the matching native platform and check the runtime files beside the host.",
                _ => $"ActiveX activation failed (HRESULT 0x{comException.HResult:x8}): {comException.Message}"
            };
        }

        return exception.Message;
    }

    private static string ExplainOperationFailure(Exception exception)
    {
        Exception cause = exception.GetBaseException();
        return cause is COMException
            ? $"HRESULT 0x{cause.HResult:x8}: {cause.Message}"
            : cause.Message;
    }

    private async Task EnforceTimeoutAsync()
    {
        try
        {
            await Task.Delay(
                TimeSpan.FromSeconds(_options.TimeoutSeconds),
                _watchdogCancellation.Token).ConfigureAwait(false);
        }
        catch (OperationCanceledException)
        {
            return;
        }

        AddResult(
            "Timeout",
            false,
            $"Automated hosting did not finish within {_options.TimeoutSeconds} seconds.");
        ExitCode = 2;
        SaveResults();
        Environment.Exit(2);
    }

    protected override void Dispose(bool disposing)
    {
        if (disposing)
        {
            _diagnosticTimer.Stop();
            _diagnosticTimer.Dispose();
            DisposeHostedControl();
            _watchdogCancellation.Dispose();
            if (Directory.Exists(_testDatasetDirectory))
            {
                Directory.Delete(_testDatasetDirectory, recursive: true);
            }
        }
        base.Dispose(disposing);
    }

    private static uint ColorToColorRef(Color color) =>
        (uint)(color.R | (color.G << 8) | (color.B << 16));

    // Values mirror mwg::activex::MouseMode and deliberately differ from the
    // MapWinGIS 5 tkCursorMode numbering.
    private enum HostMouseMode
    {
        Pan = 0,
        ZoomIn = 1,
        ZoomOut = 2
    }

    private sealed record GeometryDataset(
        string Path,
        string Name,
        long FeatureCount,
        bool HasFill);
    private sealed record PerformanceDataset(
        string Path,
        string Name,
        long FeatureCount);

    private const uint PrintWindowRenderFullContent = 0x00000002;

    [StructLayout(LayoutKind.Sequential)]
    private struct NativeRect
    {
        public int Left;
        public int Top;
        public int Right;
        public int Bottom;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct CursorInfo
    {
        public uint Size;
        public uint Flags;
        public IntPtr Cursor;
        public Point Position;
    }

    [DllImport("user32.dll")]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool GetWindowRect(IntPtr window, out NativeRect rect);

    [DllImport("user32.dll")]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool PrintWindow(IntPtr window, IntPtr dc, uint flags);

    [DllImport("user32.dll")]
    private static extern uint GetSysColor(int index);

    [DllImport("user32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool SetCursorPos(int x, int y);

    [DllImport("user32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool GetCursorInfo(ref CursorInfo cursorInfo);

    [DllImport("user32.dll")]
    private static extern IntPtr GetForegroundWindow();

    [DllImport("user32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool SetForegroundWindow(IntPtr window);

    [DllImport("user32.dll")]
    private static extern IntPtr GetFocus();

    [DllImport("user32.dll")]
    private static extern void keybd_event(
        byte virtualKey,
        byte scanCode,
        uint flags,
        UIntPtr extraInfo);

    [DllImport("user32.dll")]
    private static extern void mouse_event(
        uint flags,
        uint dx,
        uint dy,
        uint data,
        UIntPtr extraInfo);

    private sealed record CheckResult(
        string Check,
        bool Passed,
        string Details,
        bool Skipped);
    private sealed record TestReport(bool Automated, int ExitCode, IReadOnlyList<CheckResult> Checks);
    private sealed record CheckOutcome(string Details, bool Skipped);
    private sealed record MapFillMetrics(long PixelCount, double CenterX, double CenterY);
    private sealed record RenderColorMetrics(long FillPixelCount, long OutlinePixelCount);

    private static IntPtr GetVisibleCursorHandle()
    {
        var cursorInfo = new CursorInfo
        {
            Size = (uint)Marshal.SizeOf<CursorInfo>()
        };
        if (!GetCursorInfo(ref cursorInfo) ||
            (cursorInfo.Flags & CursorShowing) == 0 ||
            cursorInfo.Cursor == IntPtr.Zero)
        {
            throw new InvalidOperationException(
                $"Windows did not report a visible cursor over the test host " +
                $"(flags=0x{cursorInfo.Flags:x}, cursor=0x{cursorInfo.Cursor.ToInt64():x}, " +
                $"focus=0x{GetFocus().ToInt64():x}, " +
                $"foreground=0x{GetForegroundWindow().ToInt64():x}).");
        }

        return cursorInfo.Cursor;
    }
}
