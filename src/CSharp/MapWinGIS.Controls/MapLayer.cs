// SPDX-License-Identifier: MPL-2.0

namespace MapWinGIS.Controls;

public enum MapLayerKind
{
    Unknown = -1,
    Vector = 0
}

public sealed record MapLayerDrawingOptions(
    Color FillColor,
    int FillTransparency,
    bool FillVisible,
    Color OutlineColor,
    int OutlineTransparency,
    int OutlineWidth,
    bool OutlineVisible,
    int LineWidth,
    bool LineVisible,
    int PointDiameter,
    int PointOutlineWidth,
    bool PointVisible);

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
        MapLayerKind kind,
        MapLayerDrawingOptions? drawingOptions = null)
    {
        Id = id;
        Name = name;
        Position = position;
        Visible = visible;
        GeometryType = geometryType;
        FeatureCount = featureCount;
        SourcePath = sourcePath;
        Kind = kind;
        DrawingOptions = drawingOptions ?? new MapLayerDrawingOptions(
            Color.FromArgb(61, 122, 169),
            0,
            true,
            Color.FromArgb(24, 58, 82),
            0,
            1,
            true,
            1,
            true,
            6,
            1,
            true);
    }

    public long Id { get; }

    public string Name { get; }

    public int Position { get; }

    public bool Visible { get; }

    public int GeometryType { get; }

    public long FeatureCount { get; }

    public string SourcePath { get; }

    public MapLayerKind Kind { get; }

    public MapLayerDrawingOptions DrawingOptions { get; }
}
