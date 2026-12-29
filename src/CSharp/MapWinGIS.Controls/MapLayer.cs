// SPDX-License-Identifier: MPL-2.0

namespace MapWinGIS.Controls;

public enum MapLayerKind
{
    Unknown = -1,
    Vector = 0
}

public sealed class MapLayer
{
    public MapLayer(
        long id,
        string name,
        int position,
        bool visible,
        int geometryType,
        long featureCount,
        string sourcePath,
        MapLayerKind kind)
    {
        Id = id;
        Name = name;
        Position = position;
        Visible = visible;
        GeometryType = geometryType;
        FeatureCount = featureCount;
        SourcePath = sourcePath;
        Kind = kind;
    }

    public long Id { get; }

    public string Name { get; }

    public int Position { get; }

    public bool Visible { get; }

    public int GeometryType { get; }

    public long FeatureCount { get; }

    public string SourcePath { get; }

    public MapLayerKind Kind { get; }
}
