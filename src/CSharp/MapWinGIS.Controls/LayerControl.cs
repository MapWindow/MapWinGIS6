// SPDX-License-Identifier: MPL-2.0

using System.ComponentModel;
using System.Diagnostics;
using System.Drawing.Drawing2D;
using System.Runtime.InteropServices;

namespace MapWinGIS.Controls;

public sealed class LayerControlErrorEventArgs(Exception exception) : EventArgs
{
    public Exception Exception { get; } = exception;
}

[DesignerCategory("Control")]
public sealed class LayerControl : UserControl
{
    private const int InvalidArgumentHResult = unchecked((int)0x80070057);
    private const int IconLogicalSize = 24;

    private enum ShapeType
    {
        Point = 1,
        Polyline = 3,
        Polygon = 5,
        MultiPoint = 8,
        PointZ = 11,
        PolylineZ = 13,
        PolygonZ = 15,
        MultiPointZ = 18,
        PointM = 21,
        PolylineM = 23,
        PolygonM = 25,
        MultiPointM = 28
    }

    private readonly ListView _listView;
    private readonly ImageList _imageList = new();
    private readonly Dictionary<LayerIconKey, Bitmap> _iconCache = [];
    private readonly Dictionary<LayerIconKey, int> _iconIndexes = [];
    private readonly HashSet<LayerIconKey> _populatedIconKeys = [];
    private readonly ContextMenuStrip _contextMenu = new();
    private readonly ToolStripMenuItem _moveUp = new("Move up");
    private readonly ToolStripMenuItem _moveDown = new("Move down");
    private readonly ToolStripMenuItem _rename = new("Rename");
    private readonly ToolStripMenuItem _remove = new("Remove");
    private readonly ToolStripMenuItem _zoomTo = new("Zoom to layer");
    private ILayerMapAdapter? _adapter;
    private object? _map;
    private bool _synchronizing;
    private bool _refreshPending;
    private bool _fullRefreshPending;
    private readonly HashSet<long> _pendingStyleChanges = [];
    private bool _selectionPending;
    private bool _disposed;
    private int _iconPixelSize;
    private int _populatedIconPixelSize;
    private long? _selectedLayerId;
    private IReadOnlyList<MapLayer> _displayedLayers = [];

    public LayerControl()
    {
        _iconPixelSize = PixelsForLogicalSize(IconLogicalSize);
        _imageList.ColorDepth = ColorDepth.Depth32Bit;
        _imageList.ImageSize = new Size(_iconPixelSize, _iconPixelSize);
        RefreshIconList([]);

        _listView = new ListView
        {
            BorderStyle = BorderStyle.None,
            CheckBoxes = true,
            Dock = DockStyle.Fill,
            FullRowSelect = true,
            HideSelection = false,
            LabelEdit = true,
            MultiSelect = false,
            ShowItemToolTips = true,
            SmallImageList = _imageList,
            View = View.Details
        };
        _listView.Columns.Add("Layer", 160);
        _listView.Columns.Add("Features", 70, HorizontalAlignment.Right);
        _listView.Columns.Add("ID", 75, HorizontalAlignment.Right);
        _listView.ItemChecked += OnItemChecked;
        _listView.ItemSelectionChanged += OnSelectionChanged;
        _listView.AfterLabelEdit += OnAfterLabelEdit;
        _listView.KeyDown += OnKeyDown;
        _listView.ContextMenuStrip = _contextMenu;
        Controls.Add(_listView);

        _zoomTo.Click += (_, _) => ExecuteOnSelected(layer => _adapter?.ZoomToLayer(layer.Id));
        _rename.Click += (_, _) => BeginRename();
        _moveUp.Click += (_, _) => MoveSelected(1);
        _moveDown.Click += (_, _) => MoveSelected(-1);
        _remove.Click += (_, _) => ExecuteOnSelected(layer => _adapter?.RemoveLayer(layer.Id));
        _contextMenu.Items.AddRange(
        [
            _zoomTo,
            _rename,
            new ToolStripSeparator(),
            _moveUp,
            _moveDown,
            new ToolStripSeparator(),
            _remove
        ]);
        _contextMenu.Opening += OnContextMenuOpening;
        CreateControl();
        _ = Handle;
    }

    public event EventHandler<SelectedLayerChangedEventArgs>? SelectedLayerChanged;

    public event EventHandler<LayerControlErrorEventArgs>? Error;

    [DesignerSerializationVisibility(DesignerSerializationVisibility.Hidden)]
    public object? Map
    {
        get => _map;
        set
        {
            ObjectDisposedException.ThrowIf(_disposed, this);
            if (ReferenceEquals(_map, value) &&
                (value is null ||
                 _adapter is not ComLayerMapAdapter comAdapter ||
                 comAdapter.IsBoundTo(value)))
            {
                return;
            }

            DetachAdapter();
            if (value is not null)
            {
                var adapter = new ComLayerMapAdapter(value, this);
                _map = value;
                AttachAdapter(adapter);
            }
        }
    }

    [DesignerSerializationVisibility(DesignerSerializationVisibility.Hidden)]
    public MapLayer? SelectedLayer =>
        _selectedLayerId is long id
            ? _displayedLayers.FirstOrDefault(layer => layer.Id == id)
            : null;

    [Category("Behavior")]
    [DefaultValue(true)]
    public bool ContextMenuEnabled { get; set; } = true;

    [Category("Behavior")]
    [DefaultValue(true)]
    public bool ReorderingEnabled { get; set; } = true;

    public void Reload()
    {
        ObjectDisposedException.ThrowIf(_disposed, this);
        if (InvokeRequired)
        {
            BeginInvoke(ReloadSafely);
            return;
        }

        ReloadCore();
    }

    protected override void Dispose(bool disposing)
    {
        if (disposing)
        {
            _disposed = true;
            try
            {
                DetachAdapter();
            }
            finally
            {
                try
                {
                    _listView.SmallImageList = null;
                    _listView.ContextMenuStrip = null;
                    base.Dispose(disposing);
                }
                finally
                {
                    _contextMenu.Dispose();
                    _imageList.Dispose();
                    foreach (Bitmap image in _iconCache.Values)
                    {
                        image.Dispose();
                    }
                    _iconCache.Clear();
                }
            }

            return;
        }

        base.Dispose(disposing);
    }

    protected override void OnDpiChangedAfterParent(EventArgs e)
    {
        base.OnDpiChangedAfterParent(e);
        int pixelSize = PixelsForLogicalSize(IconLogicalSize);
        if (_iconPixelSize == pixelSize)
        {
            return;
        }

        _imageList.Images.Clear();
        foreach (Bitmap image in _iconCache.Values)
        {
            image.Dispose();
        }
        _iconCache.Clear();
        _iconPixelSize = pixelSize;
        _imageList.ImageSize = new Size(pixelSize, pixelSize);
        ReplaceItems(_displayedLayers);
    }

    internal IReadOnlyList<MapLayer> DisplayedLayers => _displayedLayers;

    internal void AttachAdapterForTesting(ILayerMapAdapter adapter)
    {
        DetachAdapter();
        _map = adapter;
        AttachAdapter(adapter);
    }

    internal void SelectLayerForTesting(long layerId)
    {
        ListViewItem? item = _listView.Items
            .Cast<ListViewItem>()
            .FirstOrDefault(candidate =>
                candidate.Tag is MapLayer layer && layer.Id == layerId);
        if (item is not null)
        {
            item.Selected = true;
        }
    }

    internal void SetLayerVisibleThroughUiForTesting(long layerId, bool visible)
    {
        FindItem(layerId).Checked = visible;
    }

    internal void RenameLayerThroughUiForTesting(long layerId, string name)
    {
        int index = _listView.Items.IndexOf(FindItem(layerId));
        var args = new LabelEditEventArgs(index, name);
        OnAfterLabelEdit(_listView, args);
    }

    internal void ClickMoveUpForTesting()
    {
        ClickForTesting(_moveUp);
    }

    internal void ClickMoveDownForTesting()
    {
        ClickForTesting(_moveDown);
    }

    internal void ClickRemoveForTesting()
    {
        ClickForTesting(_remove);
    }

    internal void ClickZoomForTesting()
    {
        ClickForTesting(_zoomTo);
    }

    internal int ItemIndexForTesting(long layerId) =>
        _listView.Items
            .Cast<ListViewItem>()
            .Select((item, index) => (item, index))
            .Where(entry => entry.item.Tag is MapLayer layer && layer.Id == layerId)
            .Select(entry => entry.index)
            .Single();

    internal int ItemImageIndexForTesting(long layerId) =>
        FindItem(layerId).ImageIndex;

    internal Size ImageSizeForTesting => _imageList.ImageSize;

    internal int ImageCountForTesting => _imageList.Images.Count;

    internal Bitmap ItemImageForTesting(long layerId)
    {
        ListViewItem item = FindItem(layerId);
        using Image stored = _imageList.Images[item.ImageIndex];
        return (Bitmap)stored.Clone();
    }

    internal bool IsItemCheckedForTesting(long layerId) =>
        FindItem(layerId).Checked;

    private void AttachAdapter(ILayerMapAdapter adapter)
    {
        _adapter = adapter;
        _adapter.LayersChanged += OnLayersChanged;
        _adapter.LayerStyleChanged += OnLayerStyleChanged;
        _adapter.MapDisposed += OnAdapterMapDisposed;
        try
        {
            ReloadCore();
        }
        catch
        {
            DetachAdapter();
            throw;
        }
    }

    private void DetachAdapter()
    {
        ILayerMapAdapter? adapter = _adapter;
        _adapter = null;
        _map = null;
        _refreshPending = false;
        _fullRefreshPending = false;
        _pendingStyleChanges.Clear();
        if (adapter is not null)
        {
            adapter.LayersChanged -= OnLayersChanged;
            adapter.LayerStyleChanged -= OnLayerStyleChanged;
            adapter.MapDisposed -= OnAdapterMapDisposed;
            try
            {
                adapter.Dispose();
            }
            finally
            {
                ReplaceItems([]);
            }

            return;
        }

        ReplaceItems([]);
    }

    private void OnLayersChanged(object? sender, EventArgs e)
    {
        if (!ReferenceEquals(sender, _adapter))
        {
            return;
        }

        MarshalToUi(ScheduleReload);
    }

    private void OnLayerStyleChanged(
        object? sender,
        LayerStyleChangedEventArgs e)
    {
        if (!ReferenceEquals(sender, _adapter))
        {
            return;
        }

        MarshalToUi(() => ScheduleStyleReload(e.LayerId));
    }

    private void OnAdapterMapDisposed(object? sender, EventArgs e)
    {
        if (!ReferenceEquals(sender, _adapter))
        {
            return;
        }

        MarshalToUi(DetachAdapter);
    }

    private void MarshalToUi(Action action)
    {
        if (InvokeRequired)
        {
            BeginInvoke(action);
            return;
        }

        action();
    }

    private void ReloadCore()
    {
        if (_adapter is null)
        {
            ReplaceItems([]);
            return;
        }

        ReplaceItems(_adapter.GetLayers());
    }

    private void ReloadSafely()
    {
        if (_disposed)
        {
            return;
        }

        TryExecuteAdapterOperation(ReloadCore);
    }

    private void ScheduleReload()
    {
        if (_disposed || _fullRefreshPending)
        {
            return;
        }

        _fullRefreshPending = true;
        _pendingStyleChanges.Clear();
        ScheduleRefresh();
    }

    private void ScheduleStyleReload(long layerId)
    {
        if (_disposed || _fullRefreshPending ||
            !_pendingStyleChanges.Add(layerId))
        {
            return;
        }

        ScheduleRefresh();
    }

    private void ScheduleRefresh()
    {
        if (!_refreshPending)
        {
            _refreshPending = true;
            BeginInvoke(FlushReload);
        }
    }

    private void FlushReload()
    {
        _refreshPending = false;
        if (_disposed)
        {
            return;
        }

        bool fullRefresh = _fullRefreshPending;
        long[] styleChanges = [.. _pendingStyleChanges];
        _fullRefreshPending = false;
        _pendingStyleChanges.Clear();
        if (fullRefresh)
        {
            TryExecuteAdapterOperation(ReloadCore);
            return;
        }

        TryExecuteAdapterOperation(() => ReloadDrawingOptions(styleChanges));
    }

    private void ReloadDrawingOptions(IEnumerable<long> layerIds)
    {
        if (_adapter is null)
        {
            return;
        }

        var replacements = _displayedLayers.ToDictionary(layer => layer.Id);
        bool changed = false;
        foreach (long layerId in layerIds)
        {
            if (!replacements.TryGetValue(layerId, out MapLayer? layer))
            {
                continue;
            }

            MapLayerDrawingOptions drawingOptions;
            try
            {
                drawingOptions = _adapter.GetLayerDrawingOptions(layerId);
            }
            catch (Exception ex) when (
                (ex is COMException or ArgumentException) &&
                ex.HResult == InvalidArgumentHResult)
            {
                continue;
            }

            if (layer.DrawingOptions == drawingOptions)
            {
                continue;
            }

            replacements[layerId] = new MapLayer(
                layer.Id,
                layer.Name,
                layer.Position,
                layer.Visible,
                layer.GeometryType,
                layer.FeatureCount,
                layer.SourcePath,
                layer.Kind,
                drawingOptions);
            changed = true;
        }

        if (changed)
        {
            ReplaceItems([.. replacements.Values]);
        }
    }

    private void ReplaceItems(IReadOnlyList<MapLayer> layers)
    {
        long? selectedId = _selectedLayerId;
        bool wasSuppressing = _synchronizing;
        _synchronizing = true;
        try
        {
            var ordered = layers.OrderByDescending(layer => layer.Position).ToArray();
            _displayedLayers = ordered;
            _listView.BeginUpdate();
            try
            {
                RefreshIconList(ordered);
                _listView.Items.Clear();
                foreach (MapLayer layer in ordered)
                {
                    var item = new ListViewItem(
                        [layer.Name, layer.FeatureCount.ToString(), layer.Id.ToString()],
                        LayerImageIndex(layer))
                    {
                        Checked = layer.Visible,
                        Tag = layer,
                        ToolTipText = BuildToolTip(layer)
                    };
                    _listView.Items.Add(item);
                    item.Selected = selectedId == layer.Id;
                }
            }
            finally
            {
                _listView.EndUpdate();
            }
        }
        finally
        {
            _synchronizing = wasSuppressing;
        }

        long? currentId = SelectedIdAfterRefresh(layers, selectedId);
        SetSelectedLayer(currentId);
    }

    private static long? SelectedIdAfterRefresh(
        IReadOnlyList<MapLayer> layers,
        long? selectedId) =>
        selectedId is long id && layers.Any(layer => layer.Id == id)
            ? id
            : null;

    private void SetSelectedLayer(long? layerId)
    {
        if (_selectedLayerId == layerId)
        {
            return;
        }

        _selectedLayerId = layerId;
        SelectedLayerChanged?.Invoke(
            this,
            new SelectedLayerChangedEventArgs(SelectedLayer));
    }

    private void OnItemChecked(object? sender, ItemCheckedEventArgs e)
    {
        if (_synchronizing || e.Item.Tag is not MapLayer layer || _adapter is null)
        {
            return;
        }

        if (!TryExecuteAdapterOperation(
            () => _adapter?.SetLayerVisible(layer.Id, e.Item.Checked)))
        {
            bool wasSynchronizing = _synchronizing;
            _synchronizing = true;
            try
            {
                e.Item.Checked = layer.Visible;
            }
            finally
            {
                _synchronizing = wasSynchronizing;
            }
        }
    }

    private void OnSelectionChanged(object? sender, ListViewItemSelectionChangedEventArgs e)
    {
        if (!_synchronizing)
        {
            if (e.IsSelected && e.Item?.Tag is MapLayer layer)
            {
                SetSelectedLayer(layer.Id);
            }
            else if (_listView.SelectedItems.Count == 0 && !_selectionPending)
            {
                _selectionPending = true;
                BeginInvoke(ReconcileSelection);
            }
        }
    }

    private void OnAfterLabelEdit(object? sender, LabelEditEventArgs e)
    {
        if (_synchronizing || _adapter is null ||
            e.Item < 0 || e.Item >= _listView.Items.Count ||
            _listView.Items[e.Item].Tag is not MapLayer layer)
        {
            return;
        }

        if (string.IsNullOrWhiteSpace(e.Label))
        {
            e.CancelEdit = true;
            return;
        }

        e.CancelEdit = true;
        TryExecuteAdapterOperation(
            () => _adapter?.SetLayerName(layer.Id, e.Label));
    }

    private void OnKeyDown(object? sender, KeyEventArgs e)
    {
        if (e.KeyCode != Keys.F2 || SelectedLayer is null)
        {
            return;
        }

        e.Handled = true;
        BeginRename();
    }

    private void OnContextMenuOpening(object? sender, CancelEventArgs e)
    {
        if (!ContextMenuEnabled || SelectedLayer is null || _adapter is null)
        {
            e.Cancel = true;
            return;
        }

        MapLayer layer = SelectedLayer;
        _moveUp.Enabled = ReorderingEnabled && layer.Position < _displayedLayers.Count - 1;
        _moveDown.Enabled = ReorderingEnabled && layer.Position > 0;
        _rename.Enabled = true;
        _remove.Enabled = true;
        _zoomTo.Enabled = true;
    }

    private void BeginRename()
    {
        _listView.SelectedItems
            .Cast<ListViewItem>()
            .FirstOrDefault()?.BeginEdit();
    }

    private void MoveSelected(int delta)
    {
        if (!ReorderingEnabled)
        {
            return;
        }

        ExecuteOnSelected(layer => _adapter?.MoveLayer(layer.Id, layer.Position + delta));
    }

    private void ExecuteOnSelected(Action<MapLayer> action)
    {
        if (SelectedLayer is MapLayer layer && _adapter is not null)
        {
            TryExecuteAdapterOperation(() => action(layer));
        }
    }

    private readonly record struct LayerIconKey(
        ShapeIconKind Kind,
        MapLayerDrawingOptions? DrawingOptions);

    private enum ShapeIconKind
    {
        Unknown,
        Point,
        MultiPoint,
        Line,
        Polygon
    }

    private void RefreshIconList(IReadOnlyList<MapLayer> layers)
    {
        var desiredKeys = new List<LayerIconKey>
        {
            new(ShapeIconKind.Unknown, null)
        };
        var desired = desiredKeys.ToHashSet();
        foreach (MapLayer layer in layers)
        {
            LayerIconKey key = IconKey(layer);
            if (desired.Add(key))
            {
                desiredKeys.Add(key);
            }
        }

        if (_populatedIconPixelSize == _iconPixelSize &&
            _populatedIconKeys.SetEquals(desired))
        {
            return;
        }

        _imageList.Images.Clear();
        foreach ((LayerIconKey key, Bitmap image) in _iconCache.ToArray())
        {
            if (!desired.Contains(key))
            {
                _iconCache.Remove(key);
                image.Dispose();
            }
        }

        _iconIndexes.Clear();
        foreach (LayerIconKey key in desiredKeys)
        {
            if (!_iconCache.TryGetValue(key, out Bitmap? image))
            {
                image = DrawLayerIcon(key);
                _iconCache.Add(key, image);
            }

            _iconIndexes[key] = _imageList.Images.Count;
            _imageList.Images.Add(image);
        }

        _populatedIconKeys.Clear();
        _populatedIconKeys.UnionWith(desired);
        _populatedIconPixelSize = _iconPixelSize;
    }

    private Bitmap DrawLayerIcon(LayerIconKey key)
    {
        var bitmap = new Bitmap(_iconPixelSize, _iconPixelSize);
        using Graphics graphics = Graphics.FromImage(bitmap);
        graphics.SmoothingMode = SmoothingMode.HighQuality;
        graphics.PixelOffsetMode = PixelOffsetMode.HighQuality;
        graphics.CompositingQuality = CompositingQuality.HighQuality;
        graphics.Clear(Color.Transparent);

        float scale = _iconPixelSize / (float)IconLogicalSize;
        if (key.Kind == ShapeIconKind.Unknown || key.DrawingOptions is null)
        {
            using var font = new Font(
                FontFamily.GenericSansSerif,
                13 * scale,
                FontStyle.Bold,
                GraphicsUnit.Pixel);
            using var brush = new SolidBrush(Color.Gray);
            using var format = new StringFormat
            {
                Alignment = StringAlignment.Center,
                LineAlignment = StringAlignment.Center
            };
            graphics.DrawString(
                "?",
                font,
                brush,
                new RectangleF(0, 0, _iconPixelSize, _iconPixelSize),
                format);
            return bitmap;
        }

        MapLayerDrawingOptions options = key.DrawingOptions;
        switch (key.Kind)
        {
        case ShapeIconKind.Polygon:
            DrawPolygonIcon(graphics, options, scale);
            break;
        case ShapeIconKind.Line:
            DrawLineIcon(graphics, options, scale);
            break;
        case ShapeIconKind.Point:
            DrawPointIcon(
                graphics,
                options,
                scale,
                new PointF(12 * scale, 12 * scale),
                18);
            break;
        case ShapeIconKind.MultiPoint:
            DrawPointIcon(
                graphics,
                options,
                scale,
                new PointF(8 * scale, 9 * scale),
                7);
            DrawPointIcon(
                graphics,
                options,
                scale,
                new PointF(16 * scale, 8 * scale),
                7);
            DrawPointIcon(
                graphics,
                options,
                scale,
                new PointF(12 * scale, 16 * scale),
                7);
            break;
        }

        return bitmap;
    }

    private static void DrawPolygonIcon(
        Graphics graphics,
        MapLayerDrawingOptions options,
        float scale)
    {
        var bounds = new RectangleF(
            4 * scale,
            4 * scale,
            16 * scale,
            16 * scale);
        if (options.FillVisible &&
            options.FillTransparency < 255)
        {
            using var brush = new SolidBrush(
                WithTransparency(options.FillColor, options.FillTransparency));
            graphics.FillRectangle(brush, bounds);
        }

        if (options.OutlineVisible &&
            options.OutlineWidth > 0 &&
            options.OutlineTransparency < 255)
        {
            using var pen = new Pen(
                WithTransparency(options.OutlineColor, options.OutlineTransparency),
                Math.Clamp(options.OutlineWidth, 1, 6) * scale);
            graphics.DrawRectangle(pen, bounds.X, bounds.Y, bounds.Width, bounds.Height);
        }
    }

    private static void DrawLineIcon(
        Graphics graphics,
        MapLayerDrawingOptions options,
        float scale)
    {
        if (!options.LineVisible ||
            options.LineWidth <= 0 ||
            options.OutlineTransparency >= 255)
        {
            return;
        }

        using var pen = new Pen(
            WithTransparency(options.OutlineColor, options.OutlineTransparency),
            Math.Min(Math.Max(1, options.LineWidth), 8) * scale);
        graphics.DrawLine(
            pen,
            4 * scale,
            19 * scale,
            20 * scale,
            5 * scale);
    }

    private static void DrawPointIcon(
        Graphics graphics,
        MapLayerDrawingOptions options,
        float scale,
        PointF center,
        float maximumDiameter)
    {
        if (!options.PointVisible || options.PointDiameter <= 0)
        {
            return;
        }

        float requestedDiameter = Math.Max(1, options.PointDiameter) * scale;
        float diameter = Math.Min(requestedDiameter, maximumDiameter * scale);
        float outlineWidth = Math.Clamp(
            Math.Max(0, options.PointOutlineWidth) *
                scale *
                diameter /
                requestedDiameter,
            0,
            diameter / 2);
        if (outlineWidth > 0 &&
            options.OutlineTransparency < 255)
        {
            using var pen = new Pen(
                WithTransparency(options.OutlineColor, options.OutlineTransparency),
                outlineWidth);
            DrawCenteredEllipse(graphics, pen, center, diameter - outlineWidth);
        }

        float fillDiameter = outlineWidth > 0
            ? diameter - 2 * outlineWidth
            : diameter;
        if (fillDiameter > 0 &&
            options.FillTransparency < 255)
        {
            using var brush = new SolidBrush(
                WithTransparency(options.FillColor, options.FillTransparency));
            FillCenteredEllipse(graphics, brush, center, fillDiameter);
        }
    }

    private static void FillCenteredEllipse(
        Graphics graphics,
        Brush brush,
        PointF center,
        float diameter)
    {
        graphics.FillEllipse(
            brush,
            center.X - diameter / 2,
            center.Y - diameter / 2,
            diameter,
            diameter);
    }

    private static void DrawCenteredEllipse(
        Graphics graphics,
        Pen pen,
        PointF center,
        float diameter)
    {
        graphics.DrawEllipse(
            pen,
            center.X - diameter / 2,
            center.Y - diameter / 2,
            diameter,
            diameter);
    }

    private static Color WithTransparency(Color color, int transparency) =>
        Color.FromArgb(
            255 - Math.Clamp(transparency, 0, 255),
            color);

    private static LayerIconKey IconKey(MapLayer layer)
    {
        ShapeIconKind kind = NormalizeShapeIconKind(layer.GeometryType);
        return new(
            kind,
            NormalizeIconDrawingOptions(kind, layer.DrawingOptions));
    }

    private static MapLayerDrawingOptions? NormalizeIconDrawingOptions(
        ShapeIconKind kind,
        MapLayerDrawingOptions? options)
    {
        if (options is null)
        {
            return null;
        }

        return kind switch
        {
            ShapeIconKind.Point or ShapeIconKind.MultiPoint => options with
            {
                FillVisible = true,
                OutlineWidth = 0,
                OutlineVisible = true,
                LineWidth = 0,
                LineVisible = false
            },
            ShapeIconKind.Line => options with
            {
                FillColor = default,
                FillTransparency = 0,
                FillVisible = false,
                OutlineWidth = 0,
                OutlineVisible = true,
                PointDiameter = 0,
                PointOutlineWidth = 0,
                PointVisible = false
            },
            ShapeIconKind.Polygon => options with
            {
                LineWidth = 0,
                LineVisible = false,
                PointDiameter = 0,
                PointOutlineWidth = 0,
                PointVisible = false
            },
            _ => null
        };
    }

    private int LayerImageIndex(MapLayer layer) =>
        _iconIndexes[IconKey(layer)];

    private static ShapeIconKind NormalizeShapeIconKind(int geometryType)
    {
        return (ShapeType)geometryType switch
        {
            ShapeType.Point or ShapeType.PointZ or ShapeType.PointM =>
                ShapeIconKind.Point,
            ShapeType.MultiPoint or ShapeType.MultiPointZ or ShapeType.MultiPointM =>
                ShapeIconKind.MultiPoint,
            ShapeType.Polyline or ShapeType.PolylineZ or ShapeType.PolylineM =>
                ShapeIconKind.Line,
            ShapeType.Polygon or ShapeType.PolygonZ or ShapeType.PolygonM =>
                ShapeIconKind.Polygon,
            _ => ShapeIconKind.Unknown
        };
    }

    private int PixelsForLogicalSize(int logicalSize) =>
        Math.Max(1, (int)Math.Round(
            logicalSize * DeviceDpi / 96.0));

    private static string BuildToolTip(MapLayer layer)
    {
        string kind = layer.Kind == MapLayerKind.Vector ? "Vector layer" : "Unknown layer kind";
        return $"{kind}\n{layer.FeatureCount} features\n{layer.SourcePath}";
    }

    private ListViewItem FindItem(long layerId) =>
        _listView.Items
            .Cast<ListViewItem>()
            .Single(item => item.Tag is MapLayer layer && layer.Id == layerId);

    private void ClickForTesting(ToolStripMenuItem item)
    {
        OnContextMenuOpening(_contextMenu, new CancelEventArgs());
        if (item.Enabled)
        {
            item.PerformClick();
        }
    }

    private void ReconcileSelection()
    {
        _selectionPending = false;
        if (_disposed || _synchronizing)
        {
            return;
        }

        SetSelectedLayer(
            _listView.SelectedItems.Count == 1 &&
            _listView.SelectedItems[0].Tag is MapLayer layer
                ? layer.Id
                : null);
    }

    private bool TryExecuteAdapterOperation(Action operation)
    {
        try
        {
            operation();
            return true;
        }
        catch (Exception ex) when (
            ex is COMException or InvalidComObjectException or ObjectDisposedException ||
            ex is ArgumentException { HResult: InvalidArgumentHResult })
        {
            Trace.TraceWarning($"The layer operation failed: {ex.Message}");
            Error?.Invoke(this, new LayerControlErrorEventArgs(ex));
            return false;
        }
    }
}
