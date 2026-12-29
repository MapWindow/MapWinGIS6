// SPDX-License-Identifier: MPL-2.0

namespace MapWinGIS.Controls;

public sealed class SelectedLayerChangedEventArgs : EventArgs
{
    public SelectedLayerChangedEventArgs(MapLayer? selectedLayer)
    {
        SelectedLayer = selectedLayer;
    }

    public MapLayer? SelectedLayer { get; }
}
