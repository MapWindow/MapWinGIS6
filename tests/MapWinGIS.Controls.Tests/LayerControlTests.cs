// SPDX-License-Identifier: MPL-2.0

using System.Runtime.InteropServices;

namespace MapWinGIS.Controls.Tests;

[TestClass]
[DoNotParallelize]
public sealed class LayerControlTests
{
    [STATestMethod]
    public void ConstructionCreatesUiHandleBeforeAdapterSubscriptions()
    {
        using var control = new LayerControl();

        Assert.IsTrue(control.IsHandleCreated);
    }

    [TestMethod]
    public void LayerSnapshotRetainsDrawingOptions()
    {
        var drawingOptions = new MapLayerDrawingOptions(
            Color.FromArgb(220, 180, 200),
            204,
            true,
            Color.FromArgb(80, 40, 60),
            230,
            2,
            true,
            3,
            true,
            12,
            2,
            true);

        MapLayer layer = Layer(
            1,
            "Polygons",
            0,
            drawingOptions: drawingOptions);

        Assert.AreSame(drawingOptions, layer.DrawingOptions);
    }

    [TestMethod]
    public void LayerSnapshotWithoutStylesUsesCoreDefaults()
    {
        MapLayer layer = Layer(1, "Polygon", 0);

        Assert.AreEqual(Color.FromArgb(61, 122, 169), layer.DrawingOptions.FillColor);
        Assert.AreEqual(0, layer.DrawingOptions.FillTransparency);
        Assert.AreEqual(Color.FromArgb(24, 58, 82), layer.DrawingOptions.OutlineColor);
        Assert.AreEqual(1, layer.DrawingOptions.OutlineWidth);
        Assert.AreEqual(6, layer.DrawingOptions.PointDiameter);
        Assert.AreEqual(1, layer.DrawingOptions.PointOutlineWidth);
    }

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
        PumpUi(() => control.DisplayedLayers.Count == 3);

        Assert.AreEqual(1, control.SelectedLayer?.Id);
        Assert.AreEqual("Renamed", control.DisplayedLayers.Single(layer => layer.Id == 1).Name);
        Assert.IsFalse(control.DisplayedLayers.Single(layer => layer.Id == 2).Visible);
        Assert.AreEqual(3, control.DisplayedLayers.Count);
        Assert.AreEqual(0, control.ItemIndexForTesting(1));
    }

    [STATestMethod]
    public void UiHandlersUpdateMapWithoutReentrantCalls()
    {
        var map = new FakeLayerMapAdapter(
            Layer(1, "One", 0),
            Layer(2, "Two", 1));
        using var control = new LayerControl();
        control.AttachAdapterForTesting(map);

        control.SetLayerVisibleThroughUiForTesting(1, false);
        control.RenameLayerThroughUiForTesting(1, "Renamed");
        control.SelectLayerForTesting(1);
        control.ClickMoveUpForTesting();
        control.ClickZoomForTesting();
        control.SelectLayerForTesting(2);
        control.ClickRemoveForTesting();
        PumpUi(() => control.DisplayedLayers.Count == 1);

        Assert.AreEqual(1, map.SetVisibleCalls);
        Assert.AreEqual(1, map.RenameCalls);
        Assert.AreEqual(1, map.MoveCalls);
        Assert.AreEqual(1, map.RemoveCalls);
        Assert.AreEqual(1, map.ZoomCalls);
        Assert.AreEqual("Renamed", control.DisplayedLayers.Single(layer => layer.Id == 1).Name);
        Assert.IsFalse(control.DisplayedLayers.Single(layer => layer.Id == 1).Visible);
        Assert.AreEqual(0, control.DisplayedLayers.Single().Position);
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
    public void SwitchingSelectionDoesNotReportTransientNull()
    {
        var map = new FakeLayerMapAdapter(
            Layer(1, "One", 0),
            Layer(2, "Two", 1));
        using var control = new LayerControl();
        var selectedIds = new List<long?>();
        control.SelectedLayerChanged += (_, args) =>
            selectedIds.Add(args.SelectedLayer?.Id);
        control.AttachAdapterForTesting(map);

        control.SelectLayerForTesting(1);
        control.SelectLayerForTesting(2);
        PumpUi(() => control.SelectedLayer?.Id == 2);

        CollectionAssert.AreEqual(new long?[] { 1, 2 }, selectedIds);
    }

    [STATestMethod]
    public void MultipatchUsesNeutralIconAndDimensionalTypesUseBaseIcons()
    {
        var map = new FakeLayerMapAdapter(
            Layer(1, "PointZ", 0, geometryType: 11),
            Layer(2, "LineM", 1, geometryType: 23),
            Layer(3, "PolygonZ", 2, geometryType: 15),
            Layer(4, "MultiPointM", 3, geometryType: 28),
            Layer(31, "MultiPatch", 4, geometryType: 31));
        using var control = new LayerControl();

        control.AttachAdapterForTesting(map);

        Assert.AreEqual(1, control.ItemImageIndexForTesting(1));
        Assert.AreEqual(3, control.ItemImageIndexForTesting(2));
        Assert.AreEqual(4, control.ItemImageIndexForTesting(3));
        Assert.AreEqual(2, control.ItemImageIndexForTesting(4));
        Assert.AreEqual(0, control.ItemImageIndexForTesting(31));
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
    public void InitialReloadFailureRollsBackBinding()
    {
        var map = new FakeLayerMapAdapter(Layer(1, "One", 0))
        {
            ThrowOnGetLayers = true
        };
        using var control = new LayerControl();

        Assert.ThrowsExactly<COMException>(
            () => control.AttachAdapterForTesting(map));

        Assert.AreEqual(1, map.DisposeCalls);
        Assert.AreEqual(0, map.SubscriptionCount);
        Assert.AreEqual(0, control.DisplayedLayers.Count);

        map.ThrowOnGetLayers = false;
        control.AttachAdapterForTesting(map);
        Assert.AreEqual(1, control.DisplayedLayers.Count);
    }

    [STATestMethod]
    public void DetachFailureStillClearsDisplayedLayers()
    {
        var map = new FakeLayerMapAdapter(Layer(1, "One", 0))
        {
            ThrowOnDispose = true
        };
        var control = new LayerControl();
        control.AttachAdapterForTesting(map);

        Assert.ThrowsExactly<InvalidOperationException>(
            () => control.Map = null);

        Assert.AreEqual(0, control.DisplayedLayers.Count);
        control.Dispose();
    }

    [STATestMethod]
    public void MapAssignmentAfterDisposeIsRejected()
    {
        var control = new LayerControl();
        control.Dispose();

        Assert.ThrowsExactly<ObjectDisposedException>(
            () => control.Map = new object());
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
        PumpUi(() => control.DisplayedLayers.Count == 0);

        Assert.AreEqual(0, control.DisplayedLayers.Count);
        Assert.IsNull(control.SelectedLayer);
    }

    [STATestMethod]
    public void PublicReloadFromWorkerThreadRunsOnUiThread()
    {
        var map = new FakeLayerMapAdapter(Layer(1, "One", 0));
        using var control = new LayerControl();
        control.AttachAdapterForTesting(map);
        int uiThread = Environment.CurrentManagedThreadId;

        Task.Run(control.Reload).GetAwaiter().GetResult();
        PumpUi(() => map.GetLayersCalls == 2);

        Assert.AreEqual(uiThread, map.LastGetLayersThreadId);
    }

    [STATestMethod]
    public void MultipleLayerEventsCoalesceIntoOneRefresh()
    {
        var map = new FakeLayerMapAdapter(Layer(1, "One", 0));
        using var control = new LayerControl();
        control.AttachAdapterForTesting(map);

        Task.WhenAll(
                Enumerable.Range(0, 20)
                    .Select(_ => Task.Run(map.RaiseLayersChanged)))
            .GetAwaiter()
            .GetResult();
        PumpUi(() => map.GetLayersCalls == 2);

        Assert.AreEqual(2, map.GetLayersCalls);
    }

    [STATestMethod]
    public void FailedUiCommandReportsErrorAndRestoresCheckbox()
    {
        var map = new FakeLayerMapAdapter(Layer(1, "One", 0))
        {
            ThrowOnCommands = true
        };
        using var control = new LayerControl();
        Exception? reported = null;
        control.Error += (_, args) => reported = args.Exception;
        control.AttachAdapterForTesting(map);

        control.SetLayerVisibleThroughUiForTesting(1, false);
        PumpUi(() => reported is not null);

        Assert.IsInstanceOfType<COMException>(reported);
        Assert.IsTrue(control.IsItemCheckedForTesting(1));
    }

    [STATestMethod]
    public void InvalidArgumentUiCommandReportsErrorAndRestoresCheckbox()
    {
        var map = new FakeLayerMapAdapter(Layer(1, "One", 0))
        {
            ThrowInvalidArgumentOnCommands = true
        };
        using var control = new LayerControl();
        Exception? reported = null;
        control.Error += (_, args) => reported = args.Exception;
        control.AttachAdapterForTesting(map);

        control.SetLayerVisibleThroughUiForTesting(1, false);
        PumpUi(() => reported is not null);

        Assert.IsInstanceOfType<ArgumentException>(reported);
        Assert.AreEqual(
            unchecked((int)0x80070057),
            reported?.HResult);
        Assert.IsTrue(control.IsItemCheckedForTesting(1));
    }

    [STATestMethod]
    public void FailedQueuedRefreshReportsErrorWithoutUpdatingUi()
    {
        var map = new FakeLayerMapAdapter(Layer(1, "One", 0));
        using var control = new LayerControl();
        Exception? reported = null;
        control.Error += (_, args) => reported = args.Exception;
        control.AttachAdapterForTesting(map);
        map.ThrowOnGetLayers = true;

        map.RaiseLayersChanged();
        PumpUi(() => reported is not null);

        Assert.IsInstanceOfType<COMException>(reported);
        Assert.AreEqual(1, control.DisplayedLayers.Count);
    }

    private static MapLayer Layer(
        long id,
        string name,
        int position,
        bool visible = true,
        int geometryType = 999,
        MapLayerDrawingOptions? drawingOptions = null) =>
        new(
            id,
            name,
            position,
            visible,
            geometryType,
            id * 10,
            $@"C:\data\{name}.shp",
            geometryType == 999 ? MapLayerKind.Unknown : MapLayerKind.Vector,
            drawingOptions);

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
