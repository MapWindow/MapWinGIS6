// SPDX-License-Identifier: MPL-2.0

using System.Runtime.InteropServices;

namespace MapWinGIS.ActiveXTestHost;

[ComImport]
[Guid("BD5B2E12-2B7D-4D45-A80E-0A3D4F0C7B61")]
[InterfaceType(ComInterfaceType.InterfaceIsIDispatch)]
internal interface IMapWinGISControlDiagnostics
{
    [DispId(1)]
    [return: MarshalAs(UnmanagedType.SafeArray, SafeArraySubType = VarEnum.VT_BSTR)]
    string[] DrainDiagnosticMessages();

    [DispId(2)]
    void ClearDiagnosticMessages();

    [DispId(3)]
    void LogDiagnostic([MarshalAs(UnmanagedType.BStr)] string message);
}
