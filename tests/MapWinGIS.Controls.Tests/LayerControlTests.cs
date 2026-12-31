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
    public void LayerIconsUseAtLeastTwentyFourPixels()
    {
        using var control = new LayerControl();

        Assert.IsTrue(control.ImageSizeForTesting.Width >= 24);
        Assert.AreEqual(
            control.ImageSizeForTesting.Width,
            control.ImageSizeForTesting.Height);
    }

    [STATestMethod]
    public void PolygonIconsRepresentDifferentFillAndOutlineStyles()
    {
        var firstStyle = DrawingOptions(
            Color.FromArgb(230, 120, 90),
            0,
            Color.FromArgb(70, 25, 15),
            0,
            4);
        var secondStyle = DrawingOptions(
            Color.FromArgb(70, 170, 220),
            0,
            Color.FromArgb(20, 60, 90),
            0,
            4);
        var map = new FakeLayerMapAdapter(
            Layer(1, "First", 0, geometryType: 5, drawingOptions: firstStyle),
            Layer(2, "Second", 1, geometryType: 5, drawingOptions: secondStyle));
        using var control = new LayerControl();
        control.AttachAdapterForTesting(map);

        Assert.AreNotEqual(
            control.ItemImageIndexForTesting(1),
            control.ItemImageIndexForTesting(2));
        Assert.AreEqual(
            firstStyle.FillColor,
            IconPixel(control, 1, 12, 12));
        Assert.AreEqual(
            firstStyle.OutlineColor,
            IconPixel(control, 1, 3, 12));
        Assert.AreEqual(
            secondStyle.FillColor,
            IconPixel(control, 2, 12, 12));
        Assert.AreEqual(
            secondStyle.OutlineColor,
            IconPixel(control, 2, 3, 12));
    }

    [STATestMethod]
    public void LineAndPointIconsUseTheirActualDrawingOptions()
    {
        var lineStyle = DrawingOptions(
            Color.Green,
            0,
            Color.FromArgb(180, 40, 110),
            0,
            1,
            lineWidth: 4);
        var pointStyle = DrawingOptions(
            Color.FromArgb(20, 150, 80),
            0,
            Color.FromArgb(120, 20, 140),
            0,
            2,
            pointDiameter: 12,
            pointOutlineWidth: 3);
        var map = new FakeLayerMapAdapter(
            Layer(1, "Line", 0, geometryType: 3, drawingOptions: lineStyle),
            Layer(2, "Point", 1, geometryType: 1, drawingOptions: pointStyle));
        using var control = new LayerControl();
        control.AttachAdapterForTesting(map);

        Assert.AreEqual(
            lineStyle.OutlineColor,
            IconPixel(control, 1, 12, 12));
        Assert.AreEqual(
            pointStyle.FillColor,
            IconPixel(control, 2, 12, 12));
        Assert.AreEqual(
            pointStyle.OutlineColor,
            IconPixel(control, 2, 7, 12));
    }

    [STATestMethod]
    public void PointIconsPreserveHollowAndTranslucentFills()
    {
        var hollowStyle = DrawingOptions(
            Color.FromArgb(0, 255, 0),
            255,
            Color.FromArgb(0, 0, 255),
            0,
            pointDiameter: 12,
            pointOutlineWidth: 2);
        var translucentStyle = DrawingOptions(
            Color.FromArgb(20, 150, 80),
            128,
            Color.FromArgb(128, 0, 128),
            0,
            pointDiameter: 12,
            pointOutlineWidth: 2);
        var map = new FakeLayerMapAdapter(
            Layer(1, "Hollow", 0, geometryType: 1, drawingOptions: hollowStyle),
            Layer(2, "Translucent", 1, geometryType: 1, drawingOptions: translucentStyle));
        using var control = new LayerControl();
        control.AttachAdapterForTesting(map);

        Assert.AreEqual(0, IconPixel(control, 1, 12, 12).A);
        Assert.AreEqual(hollowStyle.OutlineColor, IconPixel(control, 1, 7, 12));
        Assert.IsTrue(
            IconPixel(control, 2, 12, 12).A is >= 125 and <= 129);
    }

    [STATestMethod]
    public void PointIconsFollowPointStyleRatherThanPolygonVisibility()
    {
        var hiddenFill = DrawingOptions(
            Color.FromArgb(0, 255, 0),
            0,
            Color.FromArgb(0, 0, 255),
            0,
            fillVisible: false,
            pointDiameter: 12,
            pointOutlineWidth: 2);
        var transparentOutline = DrawingOptions(
            Color.FromArgb(0, 255, 0),
            0,
            Color.FromArgb(0, 0, 255),
            255,
            pointDiameter: 12,
            pointOutlineWidth: 3);
        var hiddenOutline = DrawingOptions(
            Color.FromArgb(0, 255, 0),
            0,
            Color.FromArgb(0, 0, 255),
            0,
            outlineVisible: false,
            pointDiameter: 12,
            pointOutlineWidth: 2);
        var map = new FakeLayerMapAdapter(
            Layer(1, "Hidden fill", 0, geometryType: 1, drawingOptions: hiddenFill),
            Layer(2, "Transparent outline", 1, geometryType: 1, drawingOptions: transparentOutline),
            Layer(3, "Hidden outline", 2, geometryType: 1, drawingOptions: hiddenOutline));
        using var control = new LayerControl();
        control.AttachAdapterForTesting(map);

        Assert.AreEqual(
            hiddenFill.FillColor,
            IconPixel(control, 1, 12, 12));
        Assert.AreEqual(
            transparentOutline.FillColor,
            IconPixel(control, 2, 12, 12));
        Assert.AreEqual(0, IconPixel(control, 2, 7, 12).A);
        Assert.AreEqual(
            hiddenOutline.OutlineColor,
            IconPixel(control, 3, 7, 12));
    }

    [STATestMethod]
    public void LargePointStylesFitTheirOutlinesWithoutClippingMultipoints()
    {
        var style = DrawingOptions(
            Color.FromArgb(255, 0, 0),
            0,
            Color.FromArgb(0, 0, 255),
            0,
            pointDiameter: 100,
            pointOutlineWidth: 10);
        var map = new FakeLayerMapAdapter(
            Layer(1, "Point", 0, geometryType: 1, drawingOptions: style),
            Layer(2, "MultiPoint", 1, geometryType: 8, drawingOptions: style));
        using var control = new LayerControl();
        control.AttachAdapterForTesting(map);

        Assert.AreEqual(style.FillColor, IconPixel(control, 1, 12, 12));
        Assert.AreEqual(0, IconPixel(control, 2, 12, 11).A);
    }

    [STATestMethod]
    public void WideLineAndPolygonStylesPreservePreviewGeometry()
    {
        var lineStyle = DrawingOptions(
            Color.FromArgb(0, 255, 0),
            0,
            Color.FromArgb(0, 0, 255),
            0,
            lineWidth: 100);
        var polygonStyle = DrawingOptions(
            Color.FromArgb(255, 0, 0),
            0,
            Color.FromArgb(0, 0, 255),
            0,
            100);
        var map = new FakeLayerMapAdapter(
            Layer(1, "Line", 0, geometryType: 3, drawingOptions: lineStyle),
            Layer(2, "Polygon", 1, geometryType: 5, drawingOptions: polygonStyle));
        using var control = new LayerControl();
        control.AttachAdapterForTesting(map);

        Assert.AreEqual(lineStyle.OutlineColor, IconPixel(control, 1, 12, 12));
        Assert.AreEqual(0, IconPixel(control, 1, 12, 4).A);
        Assert.AreEqual(polygonStyle.FillColor, IconPixel(control, 2, 12, 12));
    }

    [STATestMethod]
    public void IconCacheIgnoresOptionsUnusedByGeometryKind()
    {
        var lineStyle = DrawingOptions(
            Color.Green,
            64,
            Color.FromArgb(180, 40, 110),
            0,
            lineWidth: 4);
        var changedUnusedOptions = lineStyle with
        {
            FillColor = Color.Magenta,
            FillTransparency = 255,
            FillVisible = false,
            OutlineWidth = 100,
            OutlineVisible = false,
            PointDiameter = 100,
            PointOutlineWidth = 20,
            PointVisible = false
        };
        var map = new FakeLayerMapAdapter(
            Layer(1, "Line 1", 0, geometryType: 3, drawingOptions: lineStyle),
            Layer(2, "Line 2", 1, geometryType: 3, drawingOptions: changedUnusedOptions));
        using var control = new LayerControl();
        control.AttachAdapterForTesting(map);

        Assert.AreEqual(
            control.ItemImageIndexForTesting(1),
            control.ItemImageIndexForTesting(2));
    }

    [STATestMethod]
    public void PolygonIconsEncodeTransparency()
    {
        var style = DrawingOptions(
            Color.FromArgb(220, 80, 40),
            204,
            Color.FromArgb(80, 20, 10),
            230,
            4);
        var map = new FakeLayerMapAdapter(
            Layer(1, "Polygon", 0, geometryType: 5, drawingOptions: style));
        using var control = new LayerControl();
        control.AttachAdapterForTesting(map);

        int fillAlpha = IconPixel(control, 1, 12, 12).A;
        int outlineAlpha = IconPixel(control, 1, 3, 12).A;

        Assert.IsTrue(fillAlpha is >= 45 and <= 57);
        Assert.IsTrue(outlineAlpha is >= 20 and <= 31);
    }

    [STATestMethod]
    public void ChangingStyleUpdatesIconWithoutLosingSelectionOrGrowingImageList()
    {
        var original = DrawingOptions(
            Color.FromArgb(220, 80, 40),
            0,
            Color.FromArgb(80, 20, 10),
            0);
        var updated = DrawingOptions(
            Color.FromArgb(30, 120, 220),
            128,
            Color.FromArgb(10, 40, 90),
            64);
        var map = new FakeLayerMapAdapter(
            Layer(1, "Polygon", 0, geometryType: 5, drawingOptions: original));
        using var control = new LayerControl();
        control.AttachAdapterForTesting(map);
        control.SelectLayerForTesting(1);
        int imageCount = control.ImageCountForTesting;
        Color originalPixel = IconPixel(control, 1, 12, 12);

        for (int iteration = 0; iteration < 4; iteration++)
        {
            MapLayerDrawingOptions expected =
                iteration % 2 == 0 ? updated : original;
            map.SetDrawingOptions(
                1,
                expected);
            PumpUi(() =>
                control.DisplayedLayers.Single().DrawingOptions == expected);
        }

        map.SetDrawingOptions(1, updated);
        PumpUi(() =>
            control.DisplayedLayers.Single().DrawingOptions == updated);

        Assert.AreNotEqual(originalPixel, IconPixel(control, 1, 12, 12));
        Assert.IsTrue(IconPixel(control, 1, 12, 12).A < 255);
        Assert.AreEqual(1, control.SelectedLayer?.Id);
        Assert.AreEqual(updated, control.SelectedLayer?.DrawingOptions);
        Assert.AreEqual(imageCount, control.ImageCountForTesting);
        Assert.AreEqual(1, map.GetLayersCalls);
        Assert.AreEqual(5, map.GetDrawingOptionsCalls);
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
            Layer(1, "Point", 0, geometryType: 1),
            Layer(11, "PointZ", 1, geometryType: 11),
            Layer(3, "Line", 2, geometryType: 3),
            Layer(23, "LineM", 3, geometryType: 23),
            Layer(5, "Polygon", 4, geometryType: 5),
            Layer(15, "PolygonZ", 5, geometryType: 15),
            Layer(8, "MultiPoint", 6, geometryType: 8),
            Layer(28, "MultiPointM", 7, geometryType: 28),
            Layer(31, "MultiPatch", 8, geometryType: 31));
        using var control = new LayerControl();

        control.AttachAdapterForTesting(map);

        Assert.AreEqual(
            control.ItemImageIndexForTesting(1),
            control.ItemImageIndexForTesting(11));
        Assert.AreEqual(
            control.ItemImageIndexForTesting(3),
            control.ItemImageIndexForTesting(23));
        Assert.AreEqual(
            control.ItemImageIndexForTesting(5),
            control.ItemImageIndexForTesting(15));
        Assert.AreEqual(
            control.ItemImageIndexForTesting(8),
            control.ItemImageIndexForTesting(28));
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
    public void OffThreadStyleEventUsesUiThreadAndPreservesSelection()
    {
        var updated = DrawingOptions(
            Color.FromArgb(35, 150, 210),
            96,
            Color.FromArgb(10, 50, 80),
            32);
        var map = new FakeLayerMapAdapter(
            Layer(1, "Polygon", 0, geometryType: 5));
        using var control = new LayerControl();
        control.AttachAdapterForTesting(map);
        control.SelectLayerForTesting(1);
        int uiThread = Environment.CurrentManagedThreadId;

        Task.Run(() => map.SetDrawingOptions(1, updated))
            .GetAwaiter()
            .GetResult();
        PumpUi(() => control.SelectedLayer?.DrawingOptions == updated);

        Assert.AreEqual(uiThread, map.LastGetDrawingOptionsThreadId);
        Assert.AreEqual(1, control.SelectedLayer?.Id);
        Assert.AreEqual(updated, control.SelectedLayer?.DrawingOptions);
        Assert.AreEqual(1, map.GetLayersCalls);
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
        Assert.AreEqual(3, second.SubscriptionCount);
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
    public void MultipleStyleEventsCoalesceIntoOneTargetedRead()
    {
        var original = DrawingOptions(
            Color.FromArgb(220, 80, 40),
            0,
            Color.FromArgb(80, 20, 10),
            0);
        var updated = original with
        {
            FillColor = Color.FromArgb(20, 140, 230)
        };
        var map = new FakeLayerMapAdapter(
            Layer(1, "Polygon", 0, geometryType: 5, drawingOptions: original));
        using var control = new LayerControl();
        control.AttachAdapterForTesting(map);
        map.SetDrawingOptions(1, updated);
        PumpUi(() => control.DisplayedLayers.Single().DrawingOptions == updated);
        int initialReads = map.GetDrawingOptionsCalls;
        var next = updated with { FillTransparency = 64 };
        map.ReplaceDrawingOptionsForTesting(1, next);

        Task.WhenAll(
                Enumerable.Range(0, 20)
                    .Select(_ => Task.Run(() => map.RaiseLayerStyleChanged(1))))
            .GetAwaiter()
            .GetResult();
        PumpUi(() => control.DisplayedLayers.Single().DrawingOptions == next);

        Assert.AreEqual(initialReads + 1, map.GetDrawingOptionsCalls);
        Assert.AreEqual(1, map.GetLayersCalls);
    }

    [STATestMethod]
    public void MissingCoalescedStyleLayerDoesNotDiscardOtherUpdatesOrReportError()
    {
        var original = DrawingOptions(
            Color.FromArgb(220, 80, 40),
            0,
            Color.FromArgb(80, 20, 10),
            0);
        var updated = original with
        {
            FillColor = Color.FromArgb(30, 140, 220)
        };
        var map = new FakeLayerMapAdapter(
            Layer(1, "First", 0, geometryType: 5, drawingOptions: original),
            Layer(2, "Removed", 1, geometryType: 5, drawingOptions: original));
        using var control = new LayerControl();
        Exception? reported = null;
        control.Error += (_, args) => reported = args.Exception;
        control.AttachAdapterForTesting(map);

        map.ReplaceDrawingOptionsForTesting(1, updated);
        map.RemoveLayerWithoutNotification(2);
        map.RaiseLayerStyleChanged(2);
        map.RaiseLayerStyleChanged(1);
        PumpUi(() => control.DisplayedLayers
            .Single(layer => layer.Id == 1)
            .DrawingOptions == updated);

        Assert.IsNull(reported);
        Assert.AreEqual(
            updated,
            control.DisplayedLayers.Single(layer => layer.Id == 1).DrawingOptions);
        Assert.AreEqual(2, map.GetDrawingOptionsCalls);
        Assert.AreEqual(1, map.GetLayersCalls);
    }

    [STATestMethod]
    public void MissingCoalescedStyleLayerAcceptsArgumentException()
    {
        var original = DrawingOptions(
            Color.FromArgb(220, 80, 40),
            0,
            Color.FromArgb(80, 20, 10),
            0);
        var updated = original with
        {
            FillColor = Color.FromArgb(30, 140, 220)
        };
        var map = new FakeLayerMapAdapter(
            Layer(1, "First", 0, geometryType: 5, drawingOptions: original),
            Layer(2, "Removed", 1, geometryType: 5, drawingOptions: original))
        {
            ThrowArgumentExceptionForMissingDrawingOptions = true
        };
        using var control = new LayerControl();
        Exception? reported = null;
        control.Error += (_, args) => reported = args.Exception;
        control.AttachAdapterForTesting(map);

        map.ReplaceDrawingOptionsForTesting(1, updated);
        map.RemoveLayerWithoutNotification(2);
        map.RaiseLayerStyleChanged(2);
        map.RaiseLayerStyleChanged(1);
        PumpUi(() => control.DisplayedLayers
            .Single(layer => layer.Id == 1)
            .DrawingOptions == updated);

        Assert.IsNull(reported);
        Assert.AreEqual(
            updated,
            control.DisplayedLayers.Single(layer => layer.Id == 1).DrawingOptions);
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

    private static MapLayerDrawingOptions DrawingOptions(
        Color fillColor,
        int fillTransparency,
        Color outlineColor,
        int outlineTransparency,
        int outlineWidth = 1,
        int lineWidth = 1,
        int pointDiameter = 6,
        int pointOutlineWidth = 1,
        bool fillVisible = true,
        bool outlineVisible = true) =>
        new(
            fillColor,
            fillTransparency,
            fillVisible,
            outlineColor,
            outlineTransparency,
            outlineWidth,
            outlineVisible,
            lineWidth,
            true,
            pointDiameter,
            pointOutlineWidth,
            true);

    private static Color IconPixel(
        LayerControl control,
        long layerId,
        int x,
        int y)
    {
        using Bitmap icon = control.ItemImageForTesting(layerId);
        double scale = icon.Width / 24.0;
        return icon.GetPixel(
            (int)Math.Round(Math.Min(icon.Width - 1, Math.Max(0, x * scale))),
            (int)Math.Round(Math.Min(icon.Height - 1, Math.Max(0, y * scale))));
    }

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
