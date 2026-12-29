// SPDX-License-Identifier: MPL-2.0

using System.ComponentModel;
using System.Diagnostics;
using System.Reflection;
using System.Runtime.InteropServices;

namespace MapWinGIS.Controls;

internal sealed class ComLayerMapAdapter : ILayerMapAdapter
{
    private readonly ISynchronizeInvoke _synchronize;
    private readonly IComponent? _mapOwner;
    private readonly object _automation;
    private readonly IMapWinGISControl7 _control;
    private readonly IConnectionPoint _connectionPoint;
    private readonly ComEventSink _eventSink;
    private readonly int _eventCookie;
    private bool _disposed;

    public ComLayerMapAdapter(object map, ISynchronizeInvoke synchronize)
    {
        _synchronize = synchronize;
        _automation = ResolveAutomationObject(map);
        _control = _automation as IMapWinGISControl7 ??
            throw new ArgumentException(
                "The map does not expose IMapWinGISControl7.",
                nameof(map));
        var container = _automation as IConnectionPointContainer ??
            throw new ArgumentException(
                "The map does not expose an ActiveX connection point.",
                nameof(map));
        Guid eventId = typeof(IMapWinGISControlEvents).GUID;
        container.FindConnectionPoint(ref eventId, out _connectionPoint);
        _eventSink = new ComEventSink(PublishLayersChanged);
        _connectionPoint.Advise(_eventSink, out _eventCookie);

        _mapOwner = map as IComponent;
        if (_mapOwner is not null)
        {
            _mapOwner.Disposed += OnMapDisposed;
        }
    }

    public event EventHandler? LayersChanged;

    public event EventHandler? MapDisposed;

    public bool IsBoundTo(object map) =>
        ReferenceEquals(_automation, ResolveAutomationObject(map));

    public IReadOnlyList<MapLayer> GetLayers()
    {
        ObjectDisposedException.ThrowIf(_disposed, this);

        int count = _control.LayerCount;
        var layers = new List<MapLayer>(count);
        for (int position = 0; position < count; position++)
        {
            long layerId = _control.GetLayerId(position);
            int rawKind = _control.GetLayerKind(layerId);
            var kind = Enum.IsDefined(typeof(MapLayerKind), rawKind)
                ? (MapLayerKind)rawKind
                : MapLayerKind.Unknown;
            layers.Add(new MapLayer(
                layerId,
                _control.GetLayerName(layerId),
                _control.GetLayerPosition(layerId),
                _control.GetLayerVisible(layerId),
                _control.GetLayerGeometryType(layerId),
                _control.GetLayerFeatureCount(layerId),
                _control.GetLayerSourcePath(layerId),
                kind));
        }

        return layers;
    }

    public void SetLayerVisible(long layerId, bool visible)
    {
        ObjectDisposedException.ThrowIf(_disposed, this);
        _control.SetLayerVisible(layerId, visible);
    }

    public void SetLayerName(long layerId, string name)
    {
        ObjectDisposedException.ThrowIf(_disposed, this);
        _control.SetLayerName(layerId, name);
    }

    public void MoveLayer(long layerId, int newPosition)
    {
        ObjectDisposedException.ThrowIf(_disposed, this);
        _control.MoveLayer(layerId, newPosition);
    }

    public void RemoveLayer(long layerId)
    {
        ObjectDisposedException.ThrowIf(_disposed, this);
        _control.RemoveLayer(layerId);
    }

    public void ZoomToLayer(long layerId)
    {
        ObjectDisposedException.ThrowIf(_disposed, this);
        _control.ZoomToLayer(layerId);
    }

    public void Dispose()
    {
        if (_disposed)
        {
            return;
        }

        _disposed = true;
        if (_mapOwner is not null)
        {
            _mapOwner.Disposed -= OnMapDisposed;
        }

        try
        {
            _connectionPoint.Unadvise(_eventCookie);
        }
        catch (Exception ex) when (
            ex is COMException or InvalidComObjectException or ObjectDisposedException)
        {
            Trace.TraceWarning($"The map event sink could not be detached: {ex.Message}");
        }
    }

    private static object ResolveAutomationObject(object map)
    {
        if (map is IMapWinGISControl7)
        {
            return map;
        }

        PropertyInfo? property = map.GetType().GetProperty("AutomationObject");
        object? automation = property?.GetValue(map);
        return automation ??
            throw new ArgumentException(
                "The map must expose IMapWinGISControl7 or an AutomationObject property.",
                nameof(map));
    }

    private void OnMapDisposed(object? sender, EventArgs e)
    {
        PublishMapDisposed();
    }

    private void PublishLayersChanged()
    {
        MarshalToUi(() =>
        {
            if (!_disposed)
            {
                LayersChanged?.Invoke(this, EventArgs.Empty);
            }
        });
    }

    private void PublishMapDisposed()
    {
        MarshalToUi(() =>
        {
            if (!_disposed)
            {
                MapDisposed?.Invoke(this, EventArgs.Empty);
            }
        });
    }

    private void MarshalToUi(Action action)
    {
        if (_synchronize.InvokeRequired)
        {
            _synchronize.BeginInvoke(action, null);
            return;
        }

        action();
    }

    [ComVisible(true)]
    [ClassInterface(ClassInterfaceType.None)]
    private sealed class ComEventSink(Action publishLayersChanged) : IMapWinGISControlEvents
    {
        public void GdalProgress(long operationId, double progress, string message)
        {
        }

        public void GdalOperationCompleted(long operationId)
        {
        }

        public void LayerAdded(long layerId, int position)
        {
            publishLayersChanged();
        }

        public void LayerRemoved(long layerId, int position)
        {
            publishLayersChanged();
        }

        public void LayerMoved(long layerId, int oldPosition, int newPosition)
        {
            publishLayersChanged();
        }

        public void LayerVisibilityChanged(long layerId, bool visible)
        {
            publishLayersChanged();
        }

        public void LayerNameChanged(long layerId)
        {
            publishLayersChanged();
        }

        public void LayersCleared()
        {
            publishLayersChanged();
        }
    }
}
