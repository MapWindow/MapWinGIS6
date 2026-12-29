// SPDX-License-Identifier: MPL-2.0

namespace MapWinGIS.Controls.Tests;

[TestClass]
[DoNotParallelize]
public sealed class LayerControlTests
{
    [STATestMethod]
    public void AttachDisplaysPreExistingLayersWithTopLayerFirst()
    {
        var map = new FakeLayerMapAdapter(
            Layer(1, "Bottom", 0, geometryType: 5),
            Layer(2, "Middle", 1, geometryType: 3),
            Layer(3, "Top", 2, geometryType: 1));
        using var control = new LayerControl();

        control.AttachAdapterForTesting(map);

        CollectionAssert.AreEqual(
            new[] { 3L, 2L, 1L },
            control.DisplayedLayers.Select(layer => layer.Id).ToArray());
        Assert.AreEqual(0, control.ItemIndexForTesting(3));
        Assert.AreEqual(2, control.ItemIndexForTesting(1));
    }

    [STATestMethod]
    public void ExternalChangesRefreshFromMapAndPreserveSelection()
    {
        var map = new FakeLayerMapAdapter(
            Layer(1, "One", 0),
            Layer(2, "Two", 1));
        using var control = new LayerControl();
        control.AttachAdapterForTesting(map);
        control.SelectLayerForTesting(1);

        map.AddLayer(Layer(3, "Three", 2));
        map.Rename(1, "Renamed");
        map.Move(1, 2);
        map.SetVisible(2, false);
        map.RaiseLayersChanged();

        Assert.AreEqual(1, control.SelectedLayer?.Id);
        Assert.AreEqual("Renamed", control.DisplayedLayers.Single(layer => layer.Id == 1).Name);
        Assert.IsFalse(control.DisplayedLayers.Single(layer => layer.Id == 2).Visible);
        Assert.AreEqual(3, control.DisplayedLayers.Count);
        Assert.AreEqual(0, control.ItemIndexForTesting(1));
    }

    [STATestMethod]
    public void ControlCommandsUpdateMapWithoutReentrantCalls()
    {
        var map = new FakeLayerMapAdapter(
            Layer(1, "One", 0),
            Layer(2, "Two", 1));
        using var control = new LayerControl();
        control.AttachAdapterForTesting(map);

        control.SetLayerVisibleForTesting(1, false);
        control.RenameLayerForTesting(1, "Renamed");
        control.MoveLayerForTesting(1, 1);
        control.RemoveLayerForTesting(2);

        Assert.AreEqual(1, map.SetVisibleCalls);
        Assert.AreEqual(1, map.RenameCalls);
        Assert.AreEqual(1, map.MoveCalls);
        Assert.AreEqual(1, map.RemoveCalls);
        Assert.AreEqual("Renamed", control.DisplayedLayers.Single(layer => layer.Id == 1).Name);
        Assert.IsFalse(control.DisplayedLayers.Single(layer => layer.Id == 1).Visible);
        Assert.AreEqual(0, control.ItemIndexForTesting(1));
    }

    [STATestMethod]
    public void SelectionChangeReportsPublicLayerSnapshot()
    {
        var map = new FakeLayerMapAdapter(Layer(11, "Roads", 0, geometryType: 3));
        using var control = new LayerControl();
        MapLayer? selected = null;
        int notificationCount = 0;
        control.SelectedLayerChanged += (_, args) =>
        {
            notificationCount++;
            selected = args.SelectedLayer;
        };
        control.AttachAdapterForTesting(map);

        control.SelectLayerForTesting(11);

        Assert.AreEqual(1, notificationCount);
        Assert.AreEqual(11, selected?.Id);
        Assert.AreEqual(3, selected?.GeometryType);
    }

    [STATestMethod]
    public void OffThreadLayerEventIsMarshaledBeforeRefreshingUi()
    {
        var map = new FakeLayerMapAdapter(Layer(1, "One", 0));
        using var control = new LayerControl();
        control.CreateControl();
        _ = control.Handle;
        control.AttachAdapterForTesting(map);
        int uiThread = Environment.CurrentManagedThreadId;
        int callbackThread = -1;
        control.SelectedLayerChanged += (_, _) =>
        {
            callbackThread = Environment.CurrentManagedThreadId;
        };
        control.SelectLayerForTesting(1);
        callbackThread = -1;

        Task.Run(() => map.RemoveLayer(1)).GetAwaiter().GetResult();
        PumpUi(() => control.DisplayedLayers.Count == 0);

        Assert.AreEqual(uiThread, callbackThread);
        Assert.AreEqual(0, control.DisplayedLayers.Count);
    }

    [STATestMethod]
    public void DetachAndSwitchUnsubscribesAndDisposesPreviousMap()
    {
        var first = new FakeLayerMapAdapter(Layer(1, "First", 0));
        var second = new FakeLayerMapAdapter(Layer(2, "Second", 0));
        using var control = new LayerControl();
        control.AttachAdapterForTesting(first);

        control.AttachAdapterForTesting(second);
        first.AddLayer(Layer(3, "Stale", 1));
        first.RaiseLayersChanged();

        Assert.AreEqual(1, first.DisposeCalls);
        Assert.AreEqual(0, first.SubscriptionCount);
        Assert.AreEqual(2, second.SubscriptionCount);
        Assert.AreEqual(2, control.SelectedLayer?.Id ?? control.DisplayedLayers.Single().Id);
        Assert.AreEqual(1, control.DisplayedLayers.Count);
    }

    [STATestMethod]
    public void DisposedMapDetachesAndClearsTheControl()
    {
        var map = new FakeLayerMapAdapter(Layer(1, "One", 0));
        using var control = new LayerControl();
        control.AttachAdapterForTesting(map);

        map.RaiseMapDisposed();

        Assert.AreEqual(1, map.DisposeCalls);
        Assert.AreEqual(0, map.SubscriptionCount);
        Assert.AreEqual(0, control.DisplayedLayers.Count);
        Assert.IsNull(control.SelectedLayer);
    }

    [STATestMethod]
    public void ClearEventRefreshesFromEmptyMap()
    {
        var map = new FakeLayerMapAdapter(
            Layer(1, "One", 0),
            Layer(2, "Two", 1));
        using var control = new LayerControl();
        control.AttachAdapterForTesting(map);

        map.ClearLayers();

        Assert.AreEqual(0, control.DisplayedLayers.Count);
        Assert.IsNull(control.SelectedLayer);
    }

    private static MapLayer Layer(
        long id,
        string name,
        int position,
        bool visible = true,
        int geometryType = 999) =>
        new(
            id,
            name,
            position,
            visible,
            geometryType,
            id * 10,
            $@"C:\data\{name}.shp",
            geometryType == 999 ? MapLayerKind.Unknown : MapLayerKind.Vector);

    private static void PumpUi(Func<bool>? completed = null)
    {
        var deadline = DateTime.UtcNow.AddSeconds(2);
        do
        {
            Application.DoEvents();
            Thread.Sleep(10);
        }
        while (DateTime.UtcNow < deadline && completed?.Invoke() != true);
    }
}
