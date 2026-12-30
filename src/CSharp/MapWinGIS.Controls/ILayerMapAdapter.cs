// SPDX-License-Identifier: MPL-2.0

namespace MapWinGIS.Controls;

internal interface ILayerMapAdapter : IDisposable
{
    event EventHandler? LayersChanged;

    event EventHandler? MapDisposed;

    IReadOnlyList<MapLayer> GetLayers();

    void SetLayerVisible(long layerId, bool visible);

    void SetLayerName(long layerId, string name);

    void MoveLayer(long layerId, int newPosition);

    void RemoveLayer(long layerId);

    void ZoomToLayer(long layerId);
}
