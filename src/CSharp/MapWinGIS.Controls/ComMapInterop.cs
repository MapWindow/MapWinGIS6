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
[Guid("B943AA37-96AF-497C-B1D3-A8D1B6E8D0F7")]
[InterfaceType(ComInterfaceType.InterfaceIsIDispatch)]
internal interface IMapWinGISControlLayerStyle
{
    [DispId(1)]
    void GetLayerDrawingOptions(
        long layerId,
        out uint fillColor,
        out int fillTransparency,
        [MarshalAs(UnmanagedType.VariantBool)] out bool fillVisible,
        out uint outlineColor,
        out int outlineTransparency,
        out int outlineWidth,
        [MarshalAs(UnmanagedType.VariantBool)] out bool outlineVisible,
        out int lineWidth,
        [MarshalAs(UnmanagedType.VariantBool)] out bool lineVisible,
        out int pointDiameter,
        out int pointOutlineWidth,
        [MarshalAs(UnmanagedType.VariantBool)] out bool pointVisible);
}

[ComImport]
[Guid("99C05989-1215-410B-8DEC-DDB4935B54F5")]
[InterfaceType(ComInterfaceType.InterfaceIsIDispatch)]
internal interface IMapWinGISControlLayerStyle2
{
    [DispId(1)]
    void GetLayerDrawingOptions(
        long layerId,
        out uint fillColor,
        out int fillTransparency,
        [MarshalAs(UnmanagedType.VariantBool)] out bool fillVisible,
        out uint outlineColor,
        out int outlineTransparency,
        out int outlineWidth,
        [MarshalAs(UnmanagedType.VariantBool)] out bool outlineVisible,
        out int lineWidth,
        [MarshalAs(UnmanagedType.VariantBool)] out bool lineVisible,
        out int pointDiameter,
        out int pointOutlineWidth,
        [MarshalAs(UnmanagedType.VariantBool)] out bool pointVisible);

    [DispId(2)]
    void SetLayerDrawingOptions(
        long layerId,
        uint fillColor,
        int fillTransparency,
        [MarshalAs(UnmanagedType.VariantBool)] bool fillVisible,
        uint outlineColor,
        int outlineTransparency,
        int outlineWidth,
        [MarshalAs(UnmanagedType.VariantBool)] bool outlineVisible,
        int lineWidth,
        [MarshalAs(UnmanagedType.VariantBool)] bool lineVisible,
        int pointDiameter,
        int pointOutlineWidth,
        [MarshalAs(UnmanagedType.VariantBool)] bool pointVisible);
}
