// SPDX-License-Identifier: MPL-2.0

using System.Globalization;
using System.Text;

namespace MapWinGIS.ActiveXTestHost;

internal static class ShapefileFixture
{
    private const double West = 0;
    private const double East = 4;
    private const double South = 0;
    private const double North = 2;

    public static void WritePoints(
        string path,
        IReadOnlyList<(double X, double Y)> points,
        bool includeNullRecord = false)
    {
        List<byte[]> records = [.. points.Select(BuildPointRecord)];
        if (includeNullRecord)
        {
            records.Add(BuildNullRecord());
        }

        Write(path, 1, records, GetBounds(points));
    }

    public static void WriteMultiPoints(
        string path,
        IReadOnlyList<IReadOnlyList<(double X, double Y)>> parts)
    {
        List<byte[]> records = [.. parts.Select(BuildMultiPointRecord)];
        Write(path, 8, records, GetBounds(parts.SelectMany(part => part)));
    }

    public static void WritePolylines(
        string path,
        IReadOnlyList<IReadOnlyList<(double X, double Y)>> lines)
    {
        List<byte[]> records =
        [
            .. lines.Select(line =>
                BuildMultipartRecord(3, new[] { line }))
        ];
        Write(path, 3, records, GetBounds(lines.SelectMany(line => line)));
    }

    public static void WriteMultipartPolylines(
        string path,
        IReadOnlyList<IReadOnlyList<IReadOnlyList<(double X, double Y)>>> features)
    {
        List<byte[]> records =
        [
            .. features.Select(parts => BuildMultipartRecord(3, parts))
        ];
        Write(path, 3, records, GetBounds(features.SelectMany(parts => parts).SelectMany(part => part)));
    }

    public static void WritePolygons(
        string path,
        IReadOnlyList<IReadOnlyList<(double X, double Y)>> polygons)
    {
        List<byte[]> records =
        [
            .. polygons.Select(polygon =>
                BuildMultipartRecord(5, new[] { polygon }))
        ];
        Write(path, 5, records, GetBounds(polygons.SelectMany(polygon => polygon)));
    }

    public static IReadOnlyList<(double X, double Y)> CreatePointGrid(
        int columns,
        int rows)
    {
        if (columns <= 0 || rows <= 0)
        {
            throw new ArgumentOutOfRangeException(
                nameof(columns),
                "Point-grid dimensions must be positive.");
        }

        var points = new List<(double X, double Y)>(columns * rows);
        for (int row = 0; row < rows; row++)
        {
            double y = South + (North - South) * (row + 1.0) / (rows + 1.0);
            for (int column = 0; column < columns; column++)
            {
                double x = West + (East - West) * (column + 1.0) / (columns + 1.0);
                points.Add((x, y));
            }
        }
        return points;
    }

    private static void Write(
        string path,
        int shapeType,
        IReadOnlyList<byte[]> records,
        (double MinX, double MinY, double MaxX, double MaxY) bounds)
    {
        string extension = Path.GetExtension(path);
        if (!extension.Equals(".shp", StringComparison.OrdinalIgnoreCase))
        {
            throw new ArgumentException("The fixture path must end in .shp.", nameof(path));
        }
        if (records.Count == 0)
        {
            throw new ArgumentException("A shapefile fixture must contain at least one record.", nameof(records));
        }

        string basePath = path[..^extension.Length];
        WriteShape(path, shapeType, records, bounds);
        WriteIndex(basePath + ".shx", shapeType, records, bounds);
        WriteAttributes(basePath + ".dbf", records.Count);
        File.WriteAllText(basePath + ".cpg", "UTF-8");
        File.WriteAllText(basePath + ".prj", ProjectionWkt);
    }

    private static void WriteShape(
        string path,
        int shapeType,
        IReadOnlyList<byte[]> records,
        (double MinX, double MinY, double MaxX, double MaxY) bounds)
    {
        using var stream = File.Create(path);
        using var writer = new BinaryWriter(stream, Encoding.ASCII);
        int fileLength = 50 + records.Sum(record => 4 + record.Length / 2);
        WriteHeader(writer, fileLength, shapeType, bounds);
        for (int index = 0; index < records.Count; index++)
        {
            WriteBigEndian(writer, index + 1);
            WriteBigEndian(writer, records[index].Length / 2);
            writer.Write(records[index]);
        }
    }

    private static void WriteIndex(
        string path,
        int shapeType,
        IReadOnlyList<byte[]> records,
        (double MinX, double MinY, double MaxX, double MaxY) bounds)
    {
        using var stream = File.Create(path);
        using var writer = new BinaryWriter(stream, Encoding.ASCII);
        WriteHeader(writer, 50 + records.Count * 4, shapeType, bounds);
        int offset = 50;
        foreach (byte[] record in records)
        {
            WriteBigEndian(writer, offset);
            WriteBigEndian(writer, record.Length / 2);
            offset += 4 + record.Length / 2;
        }
    }

    private static void WriteHeader(
        BinaryWriter writer,
        int length,
        int shapeType,
        (double MinX, double MinY, double MaxX, double MaxY) bounds)
    {
        WriteBigEndian(writer, 9994);
        for (int index = 0; index < 5; index++)
        {
            writer.Write(0);
        }
        WriteBigEndian(writer, length);
        writer.Write(1000);
        writer.Write(shapeType);
        writer.Write(bounds.MinX);
        writer.Write(bounds.MinY);
        writer.Write(bounds.MaxX);
        writer.Write(bounds.MaxY);
        for (int index = 0; index < 4; index++)
        {
            writer.Write(0.0);
        }
    }

    private static byte[] BuildNullRecord()
    {
        using var memory = new MemoryStream();
        using var writer = new BinaryWriter(memory, Encoding.ASCII);
        writer.Write(0);
        return memory.ToArray();
    }

    private static byte[] BuildPointRecord((double X, double Y) point)
    {
        using var memory = new MemoryStream();
        using var writer = new BinaryWriter(memory, Encoding.ASCII);
        writer.Write(1);
        writer.Write(point.X);
        writer.Write(point.Y);
        return memory.ToArray();
    }

    private static byte[] BuildMultiPointRecord(
        IReadOnlyList<(double X, double Y)> points)
    {
        (double MinX, double MinY, double MaxX, double MaxY) bounds = GetBounds(points);
        using var memory = new MemoryStream();
        using var writer = new BinaryWriter(memory, Encoding.ASCII);
        writer.Write(8);
        WriteBounds(writer, bounds);
        writer.Write(points.Count);
        foreach ((double x, double y) in points)
        {
            writer.Write(x);
            writer.Write(y);
        }
        return memory.ToArray();
    }

    private static byte[] BuildMultipartRecord(
        int shapeType,
        IReadOnlyList<IReadOnlyList<(double X, double Y)>> parts)
    {
        if (parts.Count == 0 || parts.Any(part => part.Count == 0))
        {
            throw new ArgumentException(
                "Multipart records must contain non-empty parts.",
                nameof(parts));
        }

        IReadOnlyList<(double X, double Y)> points =
            parts.SelectMany(part => part).ToArray();
        using var memory = new MemoryStream();
        using var writer = new BinaryWriter(memory, Encoding.ASCII);
        writer.Write(shapeType);
        WriteBounds(writer, GetBounds(points));
        writer.Write(parts.Count);
        writer.Write(points.Count);
        int offset = 0;
        foreach (IReadOnlyList<(double X, double Y)> part in parts)
        {
            writer.Write(offset);
            offset += part.Count;
        }
        foreach ((double x, double y) in points)
        {
            writer.Write(x);
            writer.Write(y);
        }
        return memory.ToArray();
    }

    private static void WriteBounds(
        BinaryWriter writer,
        (double MinX, double MinY, double MaxX, double MaxY) bounds)
    {
        writer.Write(bounds.MinX);
        writer.Write(bounds.MinY);
        writer.Write(bounds.MaxX);
        writer.Write(bounds.MaxY);
    }

    private static (double MinX, double MinY, double MaxX, double MaxY) GetBounds(
        IEnumerable<(double X, double Y)> points)
    {
        (double X, double Y)[] values = points.ToArray();
        if (values.Length == 0)
        {
            return (0, 0, 0, 0);
        }

        return (
            values.Min(point => point.X),
            values.Min(point => point.Y),
            values.Max(point => point.X),
            values.Max(point => point.Y));
    }

    private static void WriteAttributes(string path, int recordCount)
    {
        using var stream = File.Create(path);
        using var writer = new BinaryWriter(stream, Encoding.ASCII);
        writer.Write((byte)0x03);
        writer.Write((byte)26);
        writer.Write((byte)11);
        writer.Write((byte)27);
        writer.Write(recordCount);
        writer.Write((short)(33 + 2 * 32));
        writer.Write((short)21);
        writer.Write(new byte[20]);
        WriteField(writer, "id", 'N', 10, 0);
        WriteField(writer, "name", 'C', 10, 0);
        writer.Write((byte)0x0d);
        for (int index = 0; index < recordCount; index++)
        {
            writer.Write((byte)0x20);
            WritePadded(writer, (index + 1).ToString(CultureInfo.InvariantCulture), 10);
            WritePadded(writer, $"feature{index + 1}", 10);
        }
        writer.Write((byte)0x1a);
    }

    private static void WriteField(
        BinaryWriter writer,
        string name,
        char type,
        byte length,
        byte decimals)
    {
        byte[] fieldName = Encoding.ASCII.GetBytes(name.PadRight(11, '\0'));
        writer.Write(fieldName);
        writer.Write((byte)type);
        writer.Write(0);
        writer.Write(length);
        writer.Write(decimals);
        writer.Write(new byte[14]);
    }

    private static void WritePadded(BinaryWriter writer, string value, int length)
    {
        writer.Write(Encoding.ASCII.GetBytes(
            value[..Math.Min(value.Length, length)].PadRight(length)));
    }

    private static void WriteBigEndian(BinaryWriter writer, int value)
    {
        writer.Write((byte)(value >> 24));
        writer.Write((byte)(value >> 16));
        writer.Write((byte)(value >> 8));
        writer.Write((byte)value);
    }

    private const string ProjectionWkt =
        "PROJCS[\"Amersfoort / RD New\","
        + "GEOGCS[\"Amersfoort\",DATUM[\"Amersfoort\","
        + "SPHEROID[\"Bessel 1841\",6377397.155,299.1528128,"
        + "AUTHORITY[\"EPSG\",\"7004\"]],AUTHORITY[\"EPSG\",\"6289\"]],"
        + "PRIMEM[\"Greenwich\",0,AUTHORITY[\"EPSG\",\"8901\"]],"
        + "UNIT[\"degree\",0.0174532925199433,AUTHORITY[\"EPSG\",\"9122\"]],"
        + "AUTHORITY[\"EPSG\",\"4289\"]],"
        + "PROJECTION[\"Oblique_Stereographic\"],"
        + "PARAMETER[\"latitude_of_origin\",52.1561605555556],"
        + "PARAMETER[\"central_meridian\",5.38763888888889],"
        + "PARAMETER[\"scale_factor\",0.9999079],"
        + "PARAMETER[\"false_easting\",155000],"
        + "PARAMETER[\"false_northing\",463000],"
        + "UNIT[\"metre\",1,AUTHORITY[\"EPSG\",\"9001\"]],"
        + "AXIS[\"Easting\",EAST],AXIS[\"Northing\",NORTH],"
        + "AUTHORITY[\"EPSG\",\"28992\"]]";
}
