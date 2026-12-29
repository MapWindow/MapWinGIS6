// SPDX-License-Identifier: MPL-2.0

using System.ComponentModel;
using System.Diagnostics;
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
    private bool _selectionPending;
    private bool _disposed;
    private long? _selectedLayerId;
    private IReadOnlyList<MapLayer> _displayedLayers = [];

    public LayerControl()
    {
        _imageList.ColorDepth = ColorDepth.Depth32Bit;
        _imageList.ImageSize = new Size(16, 16);
        AddLayerIcons();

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
                }
            }

            return;
        }

        base.Dispose(disposing);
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
        LayerImageIndex((MapLayer)FindItem(layerId).Tag!);

    internal bool IsItemCheckedForTesting(long layerId) =>
        FindItem(layerId).Checked;

    private void AttachAdapter(ILayerMapAdapter adapter)
    {
        _adapter = adapter;
        _adapter.LayersChanged += OnLayersChanged;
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
        if (adapter is not null)
        {
            adapter.LayersChanged -= OnLayersChanged;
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
        if (_disposed || _refreshPending)
        {
            return;
        }

        _refreshPending = true;
        BeginInvoke(FlushReload);
    }

    private void FlushReload()
    {
        _refreshPending = false;
        if (!_disposed)
        {
            TryExecuteAdapterOperation(ReloadCore);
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

    private void AddLayerIcons()
    {
        AddLayerIcon("unknown", Color.Gray, "?", null);
        AddLayerIcon("point", Color.SteelBlue, "•", null);
        AddLayerIcon("multipoint", Color.SteelBlue, "⁙", null);
        AddLayerIcon("line", Color.DarkGreen, "/", null);
        AddLayerIcon("polygon", Color.SaddleBrown, "▧", null);
    }

    private void AddLayerIcon(
        string name,
        Color color,
        string label,
        Color? fill)
    {
        using Bitmap icon = DrawIcon(color, label, fill);
        _imageList.Images.Add(name, icon);
        _ = _imageList.Handle;
    }

    private static Bitmap DrawIcon(Color color, string label, Color? fill)
    {
        var bitmap = new Bitmap(16, 16);
        using Graphics graphics = Graphics.FromImage(bitmap);
        graphics.Clear(fill ?? Color.Transparent);
        using var brush = new SolidBrush(color);
        using var font = new Font(FontFamily.GenericSansSerif, 10, FontStyle.Bold);
        graphics.DrawString(label, font, brush, new PointF(-1, 0));
        return bitmap;
    }

    private static int LayerImageIndex(MapLayer layer)
    {
        return (ShapeType)layer.GeometryType switch
        {
            ShapeType.Point or ShapeType.PointZ or ShapeType.PointM => 1,
            ShapeType.MultiPoint or ShapeType.MultiPointZ or ShapeType.MultiPointM => 2,
            ShapeType.Polyline or ShapeType.PolylineZ or ShapeType.PolylineM => 3,
            ShapeType.Polygon or ShapeType.PolygonZ or ShapeType.PolygonM => 4,
            _ => 0
        };
    }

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
