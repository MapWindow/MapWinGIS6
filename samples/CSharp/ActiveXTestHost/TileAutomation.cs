// SPDX-License-Identifier: MPL-2.0

using System.Runtime.InteropServices;

namespace MapWinGIS.ActiveXTestHost;

[ComImport]
[Guid("269A47AB-AE37-418C-A14D-7FC8BC001560")]
[InterfaceType(ComInterfaceType.InterfaceIsIDispatch)]
internal interface IMapWinGISControlTiles
{
    [DispId(1)]
    bool TileLayerVisible
    {
        [return: MarshalAs(UnmanagedType.VariantBool)]
        get;
        [param: MarshalAs(UnmanagedType.VariantBool)]
        set;
    }
}
