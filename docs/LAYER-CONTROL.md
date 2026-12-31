# MapWinGIS.Controls layer control

`MapWinGIS.Controls` is a reusable .NET 10 Windows Forms library. Its
`LayerControl` displays the vector layers exposed by the public
`IMapWinGISControl7` ActiveX contract and reads drawing options through the
independent `IMapWinGISControlLayerStyle` capability. It does not access the
native Core API or create a map control.
The C# ActiveX test host is the first real consumer. It references this
project, docks the control beside its `AxHost`, and binds `Map` after the
OCX is created.

## Add the control

Reference `MapWinGIS.Controls.dll`, add `using MapWinGIS.Controls;`, and place a
`LayerControl` on a form. Bind it to the hosted ActiveX control after the OCX
exists:

```csharp
var mapHost = new ActiveXHostControl
{
    Dock = DockStyle.Fill
};
var layers = new LayerControl
{
    Dock = DockStyle.Fill
};

mapHostPanel.Controls.Add(mapHost);
layerPanel.Controls.Add(layers);
layers.Map = mapHost;
```

The bound object can implement `IMapWinGISControl7` directly, or it can expose
an `AutomationObject` property that returns the automation object. Passing the
hosting control is preferred when it implements `IComponent`, because the
layer control then observes host disposal and removes its COM event
subscription. If the host supplies the raw automation object, set `Map = null`
before disposing that object.

## Selection and commands

`SelectedLayer` is `null` or a snapshot containing the stable layer ID, name,
position, visibility, geometry type, feature count, source path, layer kind,
and complete drawing options. Drawing values are read with one COM call per
layer and include fill and outline colors, widths, visibility, point diameter,
and 0-255 transparency. Subscribe to `SelectedLayerChanged` to react to
selection changes:

```csharp
layers.SelectedLayerChanged += (_, args) =>
{
    MapLayer? layer = args.SelectedLayer;
    statusLabel.Text = layer is null ? "No layer" : layer.Name;
};
```

The top row is the top of the drawing stack. Engine position 0 is at the
bottom. The context menu supports zoom, rename, move up, move down, and remove.
Press F2 or choose Rename to edit a layer name. The visibility check box calls
the public visibility API.

Set `ContextMenuEnabled` or `ReorderingEnabled` to `false` to disable the
corresponding commands. Standard WinForms properties such as `Font`,
`BackColor`, and `ForeColor` provide basic visual customization.

## Synchronization and threading

The COM control remains authoritative. The layer control refreshes from the
automation API after add, remove, move, rename, visibility, and clear events.
The `LayerStyleChanged` event follows the same coalesced, UI-thread path but
reads only the affected layer's drawing-options snapshot. It does not reread
names, geometry metadata, feature counts, or the rest of the collection.
It suppresses UI feedback while applying a refresh, so one native operation
does not cause a second operation. Refreshes preserve selection by stable layer
ID. Events are coalesced so repeated or concurrent notifications produce one
snapshot refresh, while repeated style events for one layer produce at most
one style read per flush.

## Style previews

The list uses 24 logical-pixel, 32-bit icons that scale with the control DPI.
Each supported icon is generated from the layer's current drawing options:
polygon fill and outline, polyline color and width, or point fill, outline,
diameter, and visibility. Transparency is represented as image alpha, using
the same 0-255 convention as the rendering API. Unknown geometry types keep a
neutral question-mark icon.

The icon list is keyed by geometry family and drawing options. A refresh reuses
unchanged bitmaps, replaces changed previews, and removes unused images, so the
`ImageList` remains bounded by the styles currently displayed. The managed
control does not keep a separate color configuration and does not change
engine-owned symbology. After a targeted style refresh, both the icon and the
selected layer snapshot contain the new values while selection stays on the
same stable ID.

COM layer events can arrive on the OCX's control thread or another thread.
The internal adapter marshals them to the WinForms thread before it touches
the control. Set `Map` to another host to detach and switch subscriptions.
Setting it to `null` detaches immediately.

## Current scope

The first release displays vector layers. Tile layers are managed outside the
ordered Core map collection and are not shown. Unknown future layer or geometry
types use a neutral icon and retain their numeric geometry value. Raster
layers and layer groups remain out of scope until the engine exposes them. The
drawing options are already available in the snapshot. Hosts change symbology
through `IMapWinGISControlLayerStyle2`. Successful changes raise
`LayerStyleChanged`, so the layer control can refresh without an explicit
manual reload. The control still previews the resulting snapshot and does not
own a separate style model.
