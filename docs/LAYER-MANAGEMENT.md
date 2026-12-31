# Layer management

MapWinGIS6 uses one Core layer collection for all ordered vector map layers.
`mwg::Map` owns the collection. The ActiveX control exposes the same state
through `IMapWinGISControl7`; it does not keep a second layer list.

## Identity, order, and state

- `LayerId` is a stable 64-bit identity. IDs start at 1 and are never reused
  by one `Map`, including after `Clear`.
- Position 0 is the bottom layer and is drawn first. The last position is on
  top. Adding appends on top.
- `MoveLayer` preserves IDs and `MapLayer` references. Other positions shift.
- `RemoveLayer` releases that map layer's shared dataset reference. It does
  not invalidate other IDs or references.
- `MapLayer::Name` defaults to the source layer name. `SetLayerName` stores a
  map-only presentation override and rejects an empty name.
- Visibility affects `GetExtent(ExtentScope::VisibleLayers)` immediately.
  Render scene geometry remains cached when a layer is hidden or shown.
- Drawing options belong to the layer. `SetLayerDrawingOptions` replaces the
  complete style snapshot without changing geometry, identity, or layer state.

Core throws `InvalidArgument` for an out-of-range position or empty name. An
unknown ID returns `false` from mutating probe methods. A same-position move,
same-name assignment, or unknown ID does not produce a change notification.

The background tile provider is intentionally not part of this collection.
Tile visibility and ordering are managed through
`IMapWinGISControlTiles`. Raster layers, layer groups, and mixed layer-kind
ordering remain deferred until Core supports those data models.

## Core notifications

Subscribe with `Map::AddLayerChangeObserver`. The returned token removes the
subscription through `RemoveLayerChangeObserver`.

`MapLayerChange` reports one committed operation in call order:

| Type | Arguments used |
|---|---|
| `Added` | ID, new position |
| `Removed` | ID, old position |
| `Moved` | ID, old position, new position |
| `VisibilityChanged` | ID, new visibility |
| `NameChanged` | ID |
| `Cleared` | none |
| `DrawingOptionsChanged` | ID |

Callbacks run synchronously on the mutating thread. `Map` is not thread-safe.
Collection mutation, subscription, and unsubscription from a callback are not
supported. Core contains observer exceptions so a completed operation cannot
be rolled back by a callback.

## COM automation

`IMapWinGISControl7` derives from `IMapWinGISControl6` and is the default
control interface. Existing interface IIDs and DISPIDs are unchanged.

| DISPID | Member |
|---:|---|
| 22 | `RemoveLayer` |
| 23 | `MoveLayer` |
| 24 | `GetLayerName` |
| 25 | `SetLayerName` |
| 26 | `GetLayerVisible` |
| 27 | `SetLayerVisible` |
| 28 | `GetLayerPosition` |
| 29 | `GetLayerGeometryType` |
| 30 | `GetLayerFeatureCount` |
| 31 | `GetLayerSourcePath` |
| 32 | `GetLayerKind` |

Unknown or non-positive IDs and invalid positions return `E_INVALIDARG`.
Null output pointers return `E_POINTER`. Geometry type values use the Core
`ShapeType` values. The current `LayerKindVector` value is 0. Feature counts
and IDs use Automation `hyper` (`VT_I8`).

The event dispinterface retains
`3EC7E255-3045-4A32-A9DA-12FA310FD3F0`. Layer events use DISPIDs 3 through 9:

| DISPID | Event | Arguments |
|---:|---|---|
| 3 | `LayerAdded` | `hyper layerId`, `LONG position` |
| 4 | `LayerRemoved` | `hyper layerId`, `LONG position` |
| 5 | `LayerMoved` | `hyper layerId`, `LONG oldPosition`, `LONG newPosition` |
| 6 | `LayerVisibilityChanged` | `hyper layerId`, `VARIANT_BOOL visible` |
| 7 | `LayerNameChanged` | `hyper layerId` |
| 8 | `LayersCleared` | none |
| 9 | `LayerStyleChanged` | `hyper layerId` |

The OCX raises these on its owning COM apartment. It does not marshal them to
a host UI thread. A managed event handler can query the control immediately,
then marshal UI work with the host's synchronization context. Releasing a
host's final control reference waits until the current synchronous callback
returns.

Drawing options use an independent capability. The existing
`IMapWinGISControlLayerStyle` interface and IID remain unchanged and provide
the one-call read operation. Its derived
`IMapWinGISControlLayerStyle2` capability, IID
`99C05989-1215-410B-8DEC-DDB4935B54F5`, adds `SetLayerDrawingOptions`.
The setter accepts the complete style in one COM call. It rejects invalid
transparency, dimensions, visibility values, and unknown IDs without changing
the layer or raising `LayerStyleChanged`. An unchanged style is also a no-op.

Transparency keeps the rendering convention: 0 is opaque and 255 is fully
transparent. Map and view state, cached drawing options, and assembled scene
options are updated before the style notification is sent. Geometry is not
reread or rebuilt.

## C# usage

The C# host's interop definitions expose the `IMapWinGISControl7` methods.
For events, `ComEventsHelper` connects a delegate by the source dispinterface
IID and DISPID:

```csharp
var control = (IMapWinGISControl7)automationObject;

for (var position = 0; position < control.LayerCount; position++)
{
    var id = control.GetLayerId(position);
    Console.WriteLine(
        $"{control.GetLayerName(id)}: {control.GetLayerFeatureCount(id)} features");
    control.SetLayerVisible(id, true);
}

var eventsId = new Guid("3EC7E255-3045-4A32-A9DA-12FA310FD3F0");
void VisibilityChanged(long id, bool visible) =>
    synchronizationContext.Post(
        _ => Console.WriteLine($"Layer {id} visible: {visible}"), null);

ComEventsHelper.Combine(control, eventsId, 6, VisibilityChanged);
```

Managed clients must unsubscribe when they dispose the control binding.
