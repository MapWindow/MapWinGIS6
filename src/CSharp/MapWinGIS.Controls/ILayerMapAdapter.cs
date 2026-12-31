// SPDX-License-Identifier: MPL-2.0

namespace MapWinGIS.Controls;

internal sealed class LayerStyleChangedEventArgs(long layerId) : EventArgs
{
    public long LayerId { get; } = layerId;
}

internal interface ILayerMapAdapter : IDisposable
{
    event EventHandler? LayersChanged;

    event EventHandler<LayerStyleChangedEventArgs>? LayerStyleChanged;

    event EventHandler? MapDisposed;

    IReadOnlyList<MapLayer> GetLayers();

    MapLayerDrawingOptions GetLayerDrawingOptions(long layerId);

    void SetLayerVisible(long layerId, bool visible);

    void SetLayerName(long layerId, string name);

    void MoveLayer(long layerId, int newPosition);

    void RemoveLayer(long layerId);

    void ZoomToLayer(long layerId);
}
