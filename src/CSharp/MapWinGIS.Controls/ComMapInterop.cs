// SPDX-License-Identifier: MPL-2.0

using System.Runtime.InteropServices;

namespace MapWinGIS.Controls;

[ComImport]
[Guid("7C3D70B7-0EE5-4E60-9D2A-68B8E3F2C14A")]
[InterfaceType(ComInterfaceType.InterfaceIsIDispatch)]
internal interface IMapWinGISControl7
{
    [DispId(14)]
    void ZoomToLayer(long layerId);

    [DispId(15)]
    int LayerCount
    {
        [return: MarshalAs(UnmanagedType.I4)]
        get;
    }

    [DispId(17)]
    long GetLayerId(int position);

    [DispId(22)]
    void RemoveLayer(long layerId);

    [DispId(23)]
    void MoveLayer(long layerId, int newPosition);

    [DispId(24)]
    [return: MarshalAs(UnmanagedType.BStr)]
    string GetLayerName(long layerId);

    [DispId(25)]
    void SetLayerName(long layerId, [MarshalAs(UnmanagedType.BStr)] string name);

    [DispId(26)]
    [return: MarshalAs(UnmanagedType.VariantBool)]
    bool GetLayerVisible(long layerId);

    [DispId(27)]
    void SetLayerVisible(long layerId, [MarshalAs(UnmanagedType.VariantBool)] bool visible);

    [DispId(28)]
    int GetLayerPosition(long layerId);

    [DispId(29)]
    int GetLayerGeometryType(long layerId);

    [DispId(30)]
    long GetLayerFeatureCount(long layerId);

    [DispId(31)]
    [return: MarshalAs(UnmanagedType.BStr)]
    string GetLayerSourcePath(long layerId);

    [DispId(32)]
    int GetLayerKind(long layerId);
}

[ComImport]
[Guid("3EC7E255-3045-4A32-A9DA-12FA310FD3F0")]
[InterfaceType(ComInterfaceType.InterfaceIsIDispatch)]
[ComVisible(true)]
internal interface IMapWinGISControlEvents
{
    [DispId(1)]
    void GdalProgress(long operationId, double progress, [MarshalAs(UnmanagedType.BStr)] string message);

    [DispId(2)]
    void GdalOperationCompleted(long operationId);

    [DispId(3)]
    void LayerAdded(long layerId, int position);

    [DispId(4)]
    void LayerRemoved(long layerId, int position);

    [DispId(5)]
    void LayerMoved(long layerId, int oldPosition, int newPosition);

    [DispId(6)]
    void LayerVisibilityChanged(long layerId, [MarshalAs(UnmanagedType.VariantBool)] bool visible);

    [DispId(7)]
    void LayerNameChanged(long layerId);

    [DispId(8)]
    void LayersCleared();
}

[ComImport]
[Guid("B196B284-BAB4-101A-B69C-00AA00341D07")]
[InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
internal interface IConnectionPointContainer
{
    void EnumConnectionPoints(out IEnumConnectionPoints enumPoints);

    void FindConnectionPoint(ref Guid connectionPointId, out IConnectionPoint connectionPoint);
}

[ComImport]
[Guid("B196B286-BAB4-101A-B69C-00AA00341D07")]
[InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
internal interface IConnectionPoint
{
    void GetConnectionInterface(out Guid connectionPointId);

    void GetConnectionPointContainer(out IConnectionPointContainer container);

    void Advise([MarshalAs(UnmanagedType.IDispatch)] object sink, out int cookie);

    void Unadvise(int cookie);

    void EnumConnections(out IEnumConnections enumConnections);
}

[ComImport]
[Guid("B196B287-BAB4-101A-B69C-00AA00341D07")]
[InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
internal interface IEnumConnectionPoints
{
}

[ComImport]
[Guid("B196B285-BAB4-101A-B69C-00AA00341D07")]
[InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
internal interface IEnumConnections
{
}
