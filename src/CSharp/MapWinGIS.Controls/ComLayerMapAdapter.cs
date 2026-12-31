// SPDX-License-Identifier: MPL-2.0

using System.ComponentModel;
using System.Diagnostics;
using System.Reflection;
using System.Runtime.ExceptionServices;
using System.Runtime.InteropServices;

namespace MapWinGIS.Controls;

internal sealed class ComLayerMapAdapter : ILayerMapAdapter
{
    private delegate void LayerPositionChanged(long layerId, int position);
    private delegate void LayerMoved(
        long layerId,
        int oldPosition,
        int newPosition);
    private delegate void LayerVisibilityChanged(long layerId, bool visible);
    private delegate void LayerNameChanged(long layerId);
    private delegate void LayerStyleEvent(long layerId);
    private delegate void LayersCleared();

    private static readonly Guid EventsInterfaceId =
        new("3EC7E255-3045-4A32-A9DA-12FA310FD3F0");

    private readonly ISynchronizeInvoke _synchronize;
    private readonly IComponent? _mapOwner;
    private readonly object _automation;
    private readonly IMapWinGISControl7 _control;
    private readonly IMapWinGISControlLayerStyle? _layerStyle;
    private readonly (int DispatchId, Delegate Handler)[] _eventSubscriptions;
    private int _subscribedEventCount;
    private bool _disposed;

    public ComLayerMapAdapter(object map, ISynchronizeInvoke synchronize)
    {
        _synchronize = synchronize;
        _automation = ResolveAutomationObject(map);
        _control = _automation as IMapWinGISControl7 ??
            throw new ArgumentException(
                "The map does not expose IMapWinGISControl7.",
                nameof(map));
        _layerStyle = _automation as IMapWinGISControlLayerStyle;
        _eventSubscriptions =
        [
            (3, new LayerPositionChanged(OnLayerPositionChanged)),
            (4, new LayerPositionChanged(OnLayerPositionChanged)),
            (5, new LayerMoved(OnLayerMoved)),
            (6, new LayerVisibilityChanged(OnLayerVisibilityChanged)),
            (7, new LayerNameChanged(OnLayerNameChanged)),
            (8, new LayersCleared(OnLayersCleared)),
            (9, new LayerStyleEvent(OnLayerStyleChanged))
        ];
        try
        {
            foreach ((int dispatchId, Delegate handler) in _eventSubscriptions)
            {
                ComEventsHelper.Combine(
                    _automation,
                    EventsInterfaceId,
                    dispatchId,
                    handler);
                _subscribedEventCount++;
            }
        }
        catch
        {
            try
            {
                RemoveEventSubscriptions();
            }
            catch (Exception cleanupException)
            {
                Trace.TraceWarning(
                    $"The map event sink cleanup failed: {cleanupException.Message}");
            }
            throw;
        }

        _mapOwner = map as IComponent;
        if (_mapOwner is not null)
        {
            _mapOwner.Disposed += OnMapDisposed;
        }
    }

    public event EventHandler? LayersChanged;

    public event EventHandler<LayerStyleChangedEventArgs>? LayerStyleChanged;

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
            MapLayerDrawingOptions? drawingOptions = null;
            if (_layerStyle is not null)
            {
                drawingOptions = ReadLayerDrawingOptions(layerId);
            }
            layers.Add(new MapLayer(
                layerId,
                _control.GetLayerName(layerId),
                _control.GetLayerPosition(layerId),
                _control.GetLayerVisible(layerId),
                _control.GetLayerGeometryType(layerId),
                _control.GetLayerFeatureCount(layerId),
                _control.GetLayerSourcePath(layerId),
                kind,
                drawingOptions));
        }

        return layers;
    }

    public MapLayerDrawingOptions GetLayerDrawingOptions(long layerId)
    {
        ObjectDisposedException.ThrowIf(_disposed, this);
        return ReadLayerDrawingOptions(layerId);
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
            RemoveEventSubscriptions();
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

    private static Color FromOleColor(uint value) =>
        Color.FromArgb(
            (int)(value & 0xff),
            (int)((value >> 8) & 0xff),
            (int)((value >> 16) & 0xff));

    private MapLayerDrawingOptions ReadLayerDrawingOptions(long layerId)
    {
        if (_layerStyle is null)
        {
            throw new InvalidComObjectException(
                "The map does not expose IMapWinGISControlLayerStyle.");
        }

        _layerStyle.GetLayerDrawingOptions(
            layerId,
            out uint fillColor,
            out int fillTransparency,
            out bool fillVisible,
            out uint outlineColor,
            out int outlineTransparency,
            out int outlineWidth,
            out bool outlineVisible,
            out int lineWidth,
            out bool lineVisible,
            out int pointDiameter,
            out int pointOutlineWidth,
            out bool pointVisible);
        return new MapLayerDrawingOptions(
            FromOleColor(fillColor),
            fillTransparency,
            fillVisible,
            FromOleColor(outlineColor),
            outlineTransparency,
            outlineWidth,
            outlineVisible,
            lineWidth,
            lineVisible,
            pointDiameter,
            pointOutlineWidth,
            pointVisible);
    }

    private void OnMapDisposed(object? sender, EventArgs e)
    {
        PublishMapDisposed();
    }

    private void PublishLayersChanged()
    {
        if (_disposed)
        {
            return;
        }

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

    private void PublishLayerStyleChanged(long layerId)
    {
        if (_disposed)
        {
            return;
        }

        MarshalToUi(() =>
        {
            if (!_disposed)
            {
                LayerStyleChanged?.Invoke(
                    this,
                    new LayerStyleChangedEventArgs(layerId));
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

    private void OnLayerPositionChanged(long layerId, int position)
    {
        PublishLayersChanged();
    }

    private void OnLayerMoved(
        long layerId,
        int oldPosition,
        int newPosition)
    {
        PublishLayersChanged();
    }

    private void OnLayerVisibilityChanged(long layerId, bool visible)
    {
        PublishLayersChanged();
    }

    private void OnLayerNameChanged(long layerId)
    {
        PublishLayersChanged();
    }

    private void OnLayerStyleChanged(long layerId)
    {
        PublishLayerStyleChanged(layerId);
    }

    private void OnLayersCleared()
    {
        PublishLayersChanged();
    }

    private void RemoveEventSubscriptions()
    {
        Exception? firstException = null;
        while (_subscribedEventCount > 0)
        {
            _subscribedEventCount--;
            (int dispatchId, Delegate handler) =
                _eventSubscriptions[_subscribedEventCount];
            try
            {
                ComEventsHelper.Remove(
                    _automation,
                    EventsInterfaceId,
                    dispatchId,
                    handler);
            }
            catch (Exception exception)
            {
                firstException ??= exception;
            }
        }

        if (firstException is not null)
        {
            ExceptionDispatchInfo.Capture(firstException).Throw();
        }
    }
}
