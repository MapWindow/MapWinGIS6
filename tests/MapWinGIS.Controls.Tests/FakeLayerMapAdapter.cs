// SPDX-License-Identifier: MPL-2.0

namespace MapWinGIS.Controls.Tests;

internal sealed class FakeLayerMapAdapter : ILayerMapAdapter
{
    private EventHandler? _layersChanged;
    private EventHandler<LayerStyleChangedEventArgs>? _layerStyleChanged;
    private EventHandler? _mapDisposed;
    private readonly List<MapLayer> _layers;

    public FakeLayerMapAdapter(params MapLayer[] layers)
    {
        _layers = [.. layers];
    }

    public event EventHandler? LayersChanged
    {
        add
        {
            _layersChanged += value;
            SubscriptionCount++;
        }
        remove
        {
            _layersChanged -= value;
            SubscriptionCount--;
        }
    }

    public event EventHandler? MapDisposed
    {
        add
        {
            _mapDisposed += value;
            SubscriptionCount++;
        }
        remove
        {
            _mapDisposed -= value;
            SubscriptionCount--;
        }
    }

    public event EventHandler<LayerStyleChangedEventArgs>? LayerStyleChanged
    {
        add
        {
            _layerStyleChanged += value;
            SubscriptionCount++;
        }
        remove
        {
            _layerStyleChanged -= value;
            SubscriptionCount--;
        }
    }

    public int SubscriptionCount { get; private set; }

    public int DisposeCalls { get; private set; }

    public int SetVisibleCalls { get; private set; }

    public int RenameCalls { get; private set; }

    public int MoveCalls { get; private set; }

    public int RemoveCalls { get; private set; }

    public int ZoomCalls { get; private set; }

    public int GetLayersCalls { get; private set; }

    public int GetDrawingOptionsCalls { get; private set; }

    public int LastGetLayersThreadId { get; private set; }

    public int LastGetDrawingOptionsThreadId { get; private set; }

    public bool ThrowOnGetLayers { get; set; }

    public bool ThrowOnCommands { get; set; }

    public bool ThrowInvalidArgumentOnCommands { get; set; }

    public bool ThrowArgumentExceptionForMissingDrawingOptions { get; set; }

    public bool ThrowOnDispose { get; set; }

    public IReadOnlyList<MapLayer> GetLayers()
    {
        GetLayersCalls++;
        LastGetLayersThreadId = Environment.CurrentManagedThreadId;
        if (ThrowOnGetLayers)
        {
            throw new System.Runtime.InteropServices.COMException("Refresh failed.");
        }

        return _layers.OrderBy(layer => layer.Position).ToArray();
    }

    public MapLayerDrawingOptions GetLayerDrawingOptions(long layerId)
    {
        GetDrawingOptionsCalls++;
        LastGetDrawingOptionsThreadId = Environment.CurrentManagedThreadId;
        MapLayer? layer = _layers.SingleOrDefault(value => value.Id == layerId);
        if (layer is null)
        {
            if (ThrowArgumentExceptionForMissingDrawingOptions)
            {
                throw new ArgumentException(
                    "The layer no longer exists.",
                    nameof(layerId));
            }

            throw new System.Runtime.InteropServices.COMException(
                "The layer no longer exists.",
                unchecked((int)0x80070057));
        }

        return layer.DrawingOptions;
    }

    public void SetLayerVisible(long layerId, bool visible)
    {
        ThrowIfCommandFailure();
        SetVisibleCalls++;
        SetVisible(layerId, visible);
        RaiseLayersChanged();
    }

    public void SetLayerName(long layerId, string name)
    {
        ThrowIfCommandFailure();
        RenameCalls++;
        Rename(layerId, name);
        RaiseLayersChanged();
    }

    public void MoveLayer(long layerId, int newPosition)
    {
        ThrowIfCommandFailure();
        MoveCalls++;
        Move(layerId, newPosition);
        RaiseLayersChanged();
    }

    public void RemoveLayer(long layerId)
    {
        ThrowIfCommandFailure();
        RemoveCalls++;
        _layers.RemoveAll(layer => layer.Id == layerId);
        NormalizePositions();
        RaiseLayersChanged();
    }

    public void ZoomToLayer(long layerId)
    {
        ThrowIfCommandFailure();
        ZoomCalls++;
    }

    public void Dispose()
    {
        DisposeCalls++;
        if (ThrowOnDispose)
        {
            throw new InvalidOperationException("Dispose failed.");
        }
    }

    public void AddLayer(MapLayer layer)
    {
        _layers.Add(layer);
    }

    public void ClearLayers()
    {
        _layers.Clear();
        RaiseLayersChanged();
    }

    public void RemoveLayerWithoutNotification(long layerId)
    {
        _layers.RemoveAll(layer => layer.Id == layerId);
    }

    public void Rename(long layerId, string name)
    {
        Replace(layerId, layer => new MapLayer(
            layer.Id,
            name,
            layer.Position,
            layer.Visible,
            layer.GeometryType,
            layer.FeatureCount,
            layer.SourcePath,
            layer.Kind,
            layer.DrawingOptions));
    }

    public void Move(long layerId, int newPosition)
    {
        MapLayer layer = Find(layerId);
        int oldPosition = layer.Position;
        if (newPosition == oldPosition)
        {
            return;
        }

        foreach (MapLayer other in _layers.ToArray())
        {
            if (other.Id == layerId)
            {
                continue;
            }

            int adjustedPosition = other.Position;
            if (oldPosition < newPosition && other.Position > oldPosition && other.Position <= newPosition)
            {
                adjustedPosition--;
            }
            else if (oldPosition > newPosition && other.Position >= newPosition && other.Position < oldPosition)
            {
                adjustedPosition++;
            }

            Replace(other.Id, value => WithPosition(value, adjustedPosition));
        }

        Replace(layerId, value => WithPosition(value, newPosition));
    }

    public void SetVisible(long layerId, bool visible)
    {
        Replace(layerId, layer => new MapLayer(
            layer.Id,
            layer.Name,
            layer.Position,
            visible,
            layer.GeometryType,
            layer.FeatureCount,
            layer.SourcePath,
            layer.Kind,
            layer.DrawingOptions));
    }

    public void SetDrawingOptions(
        long layerId,
        MapLayerDrawingOptions drawingOptions)
    {
        ReplaceDrawingOptionsForTesting(layerId, drawingOptions);
        RaiseLayerStyleChanged(layerId);
    }

    public void ReplaceDrawingOptionsForTesting(
        long layerId,
        MapLayerDrawingOptions drawingOptions)
    {
        Replace(layerId, layer => new MapLayer(
            layer.Id,
            layer.Name,
            layer.Position,
            layer.Visible,
            layer.GeometryType,
            layer.FeatureCount,
            layer.SourcePath,
            layer.Kind,
            drawingOptions));
    }

    public void RaiseLayersChanged()
    {
        _layersChanged?.Invoke(this, EventArgs.Empty);
    }

    public void RaiseLayerStyleChanged(long layerId)
    {
        _layerStyleChanged?.Invoke(
            this,
            new LayerStyleChangedEventArgs(layerId));
    }

    public void RaiseMapDisposed()
    {
        _mapDisposed?.Invoke(this, EventArgs.Empty);
    }

    private MapLayer Find(long layerId) => _layers.Single(layer => layer.Id == layerId);

    private void ThrowIfCommandFailure()
    {
        if (ThrowInvalidArgumentOnCommands)
        {
            throw new ArgumentException("The layer argument is invalid.");
        }

        if (ThrowOnCommands)
        {
            throw new System.Runtime.InteropServices.COMException("Command failed.");
        }
    }

    private void Replace(long layerId, Func<MapLayer, MapLayer> replacement)
    {
        int index = _layers.FindIndex(layer => layer.Id == layerId);
        _layers[index] = replacement(_layers[index]);
    }

    private static MapLayer WithPosition(MapLayer layer, int position) =>
        new(
            layer.Id,
            layer.Name,
            position,
            layer.Visible,
            layer.GeometryType,
            layer.FeatureCount,
            layer.SourcePath,
            layer.Kind,
            layer.DrawingOptions);

    private void NormalizePositions()
    {
        int position = 0;
        foreach (MapLayer layer in _layers.OrderBy(value => value.Position).ToArray())
        {
            Replace(layer.Id, value => WithPosition(value, position++));
        }
    }
}
