// SPDX-License-Identifier: MPL-2.0

/**
 * @file TestData.h
 * @brief Declares shared raster and vector test data and fixture helpers.
 *
 * Provides generated dataset metadata, temporary-directory support, and
 * helpers for creating GeoTIFF, Shapefile, and GeoPackage fixtures.
 */
#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>

#include "mapwingis/core/Extent.h"

class GDALDriver;
class OGRLayer;

namespace mwg::test
{
    /// Registers a synthetic polygon driver. Destroy opened datasets before
    /// this helper. Its three features have polygon, null, and empty geometry;
    /// it can also simulate extent and feature-write failures.
    class VectorReadTestDriver
    {
    public:
        VectorReadTestDriver();
        ~VectorReadTestDriver();

        VectorReadTestDriver(const VectorReadTestDriver&) = delete;
        VectorReadTestDriver& operator=(const VectorReadTestDriver&) = delete;

        static constexpr const char* kPath = "MWG_VECTOR_READ_TEST:features";
        bool failOnSecondRead = false;
        bool failExtent = false;
        bool silentExtentFailure = false;
        bool warningExtentFailure = false;
        bool failSetFeature = false;
        bool simulateShapefile = false;
        bool failRecomputeExtent = false;
        bool emptyLayer = false;
        bool onlyEmptyGeometries = false;
        bool unknownCount = false;
        bool fastExtent = false;
        bool fastSpatialFilter = false;
        bool failSpatialFilter = false;
        bool failExtentCapabilityAllocation = false;
        int projectionEpsg = 0;
        bool unreadableProjection = false;
        int projectionReads = 0;
        bool ignoredFields = false;
        bool ignoredGeometry = false;
        OGRLayer* openedLayer = nullptr;
        std::string layerName = "features";
        std::string storedName = "Original";
        int storedValue = 0;
        int nextFeature = 0;
        int readCalls = 0;
        int attributeReadCalls = 0;
        int countCalls = 0;
        int extentCalls = 0;
        int spatialFilterCalls = 0;
        int recomputeExtentCalls = 0;
        std::string recomputeExtentStatement;

    private:
        std::unique_ptr<GDALDriver> _driver;
    };

    /// Writes a 12-by-8, single-band Byte GeoTIFF in EPSG:4326.
    /// Pixels have the given value. Each pixel spans one degree, with the
    /// top-left corner at (originX, 8) and rows running south.
    std::filesystem::path MakeRaster(const std::filesystem::path& directory,
                                     const std::filesystem::path& fileName = "raster.tif",
                                     double originX = 0.0,
                                     std::uint8_t pixelValue = 42);

    /// Describes the projected polygon layer written by MakeProvincesDataset().
    struct Provinces
    {
        static constexpr int kFeatureCount = 4;
        static constexpr int kEpsg = 28992;

        static constexpr const char* kLayerName = "provinces";
        static constexpr const char* kIdField = "ID";
        static constexpr const char* kNameField = "NAME";
        /// Initial declared width of NAME in generated fixtures.
        static constexpr int kNameWidth = 32;
        static constexpr const char* kAreaField = "AREA_KM2";
        static constexpr const char* kSurveyedField = "SURVEYED";
        static constexpr const char* kActiveField = "ACTIVE";

        static constexpr double kMinX = 100000.0;
        static constexpr double kMinY = 400000.0;
        static constexpr double kMaxX = 104000.0;
        static constexpr double kMaxY = 401000.0;

        /// Feature 3 has a null NAME and a null SURVEYED.
        static constexpr int kNullFeature = 3;
        /// UTF-8; feature 2 exercises non-ASCII attribute values.
        static constexpr const char* kNonAsciiName = "Frysl\u00e2n";
    };

    /// Writes four polygons with all five field types, null values, and UTF-8
    /// names. fileName must have a .shp or .gpkg extension.
    std::filesystem::path MakeProvincesDataset(const std::filesystem::path& directory,
                                               const std::string& fileName);

    /// Describes the sample layer that MakeSampleShapefile() writes, so tests
    /// can assert against it without repeating literals.
    struct SampleLayer
    {
        static constexpr int kFeatureCount = 3;

        static constexpr const char* kIdField = "ID";
        static constexpr const char* kNameField = "NAME";
        static constexpr const char* kAreaField = "AREA";

        // Feature 0..2: unit squares side by side, y in [0, 1].
        static constexpr double kMinX = 0.0;
        static constexpr double kMinY = 0.0;
        static constexpr double kMaxX = 3.0;
        static constexpr double kMaxY = 1.0;
    };

    /// Writes a GeoPackage with one polygon layer named "rectangles" that has
    /// one axis-aligned rectangle feature per extent, in the given order, and
    /// no projection. With no extents the layer is empty and has no extent.
    /// Used for map and multi-layer tests that need layers at chosen places.
    std::filesystem::path MakeRectanglesDataset(const std::filesystem::path& directory,
                                                const std::string& fileName,
                                                std::span<const Extent> rectangles);

    /// Writes a projectionless GeoPackage with one polyline layer and one
    /// non-empty line feature.
    std::filesystem::path MakeLineDataset(
        const std::filesystem::path& directory,
        const std::string& fileName);

    /// Writes a projectionless GeoPackage containing one WKT geometry.
    std::filesystem::path MakeWktGeometryDataset(
        const std::filesystem::path& directory,
        const std::string& fileName,
        int geometryType,
        const char* geometryWkt);

    /// Sets the SRS ID in both metadata tables of a generated GeoPackage.
    void SetGeoPackageSrsId(const std::filesystem::path& path, int srsId);

    /// Converts a fixture path to the UTF-8 string that GDAL expects.
    std::string ToUtf8(const std::filesystem::path& path);

    /// Writes a GeoPackage with two empty polygon layers named "first" and "second".
    std::filesystem::path MakeTwoLayerDataset(const std::filesystem::path& directory,
                                              const std::string& fileName);

    /// Writes a polygon RFC 7946 GeoJSON dataset without a CRS member.
    std::filesystem::path MakeRfc7946GeoJson(
        const std::filesystem::path& directory,
        const std::string& fileName);

    /// Creates a directory that is deleted when the object goes out of scope.
    class TempDirectory
    {
    public:
        TempDirectory();
        ~TempDirectory();

        TempDirectory(const TempDirectory&) = delete;
        TempDirectory& operator=(const TempDirectory&) = delete;

        [[nodiscard]] const std::filesystem::path& Path() const noexcept { return _path; }

    private:
        std::filesystem::path _path;
    };

    /// Writes a 3-feature polygon shapefile in EPSG:28992 with the fields
    /// described by SampleLayer, and returns the .shp path.
    /// The last feature has a NULL NAME so that null handling is covered.
    std::filesystem::path MakeSampleShapefile(const std::filesystem::path& directory,
                                              const std::string& baseName = "sample");
}
