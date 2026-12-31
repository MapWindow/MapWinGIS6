// SPDX-License-Identifier: MPL-2.0

/**
 * @file VectorDataset.cpp
 * @brief Implements OGR-backed vector datasets and layers.
 *
 * Handles feature and field access, geometry and attribute conversion,
 * indexed feature lookup, and writable dataset updates.
 */
#include "mapwingis/vector/VectorDataset.h"

#include <algorithm>
#include <cctype>
#include <limits>
#include <optional>
#include <string_view>
#include <utility>

#include <cpl_conv.h>
#include <cpl_error.h>
#include <gdal_priv.h>
#include <ogr_api.h>
#include <ogrsf_frmts.h>

#include "internal/CoordinateMetadata.h"
#include "internal/Utf8.h"
#include "internal/VectorLayerAccess.h"
#include "mapwingis/core/Error.h"
#include "mapwingis/diagnostics/PerformanceDiagnostics.h"
#include "mapwingis/gdal/GdalDiagnostics.h"
#include "mapwingis/gdal/GdalEnvironment.h"

namespace mwg
{
    using detail::ToUtf8;

    namespace
    {
        struct ReadingReset final
        {
            OGRLayer& layer;

            ~ReadingReset()
            {
                layer.ResetReading();
            }
        };

        OGRFeatureUniquePtr ReadNextFeature(OGRLayer& layer)
        {
            CPLErrorReset();
            OGRFeatureUniquePtr feature{layer.GetNextFeature()};
            GdalEnvironment::RethrowLogException();
            if (feature == nullptr && CPLGetLastErrorType() >= CE_Failure)
            {
                std::string message = "Failed to read vector layer features";
                const char* const detail = CPLGetLastErrorMsg();
                if (detail != nullptr && detail[0] != '\0')
                {
                    message += ": ";
                    message += detail;
                }
                throw CoreError(message);
            }
            return feature;
        }

        ShapeType ToShapeType(const OGRwkbGeometryType type)
        {
            const OGRwkbGeometryType flat = wkbFlatten(type);
            const bool hasZ = wkbHasZ(type) != FALSE;
            const bool hasM = wkbHasM(type) != FALSE;

            auto pick = [hasZ, hasM](const ShapeType plain, const ShapeType z, const ShapeType m)
            {
                if (hasZ) return z;
                if (hasM) return m;
                return plain;
            };

            switch (flat)
            {
            case wkbPoint:
                return pick(ShapeType::Point, ShapeType::PointZ, ShapeType::PointM);
            case wkbMultiPoint:
                return pick(ShapeType::MultiPoint, ShapeType::MultiPointZ, ShapeType::MultiPointM);
            case wkbLineString:
            case wkbMultiLineString:
            case wkbCircularString:
            case wkbCompoundCurve:
            case wkbMultiCurve:
                return pick(ShapeType::PolyLine, ShapeType::PolyLineZ, ShapeType::PolyLineM);
            case wkbPolygon:
            case wkbMultiPolygon:
            case wkbCurvePolygon:
            case wkbMultiSurface:
                return pick(ShapeType::Polygon, ShapeType::PolygonZ, ShapeType::PolygonM);
            default:
                return ShapeType::NullShape;
            }
        }

        FieldInfo ToFieldInfo(const OGRFieldDefn& defn)
        {
            FieldInfo info;
            info.name = defn.GetNameRef() != nullptr ? defn.GetNameRef() : "";
            info.width = defn.GetWidth();
            info.precision = defn.GetPrecision();

            switch (defn.GetType())
            {
            case OFTInteger:
                info.type = defn.GetSubType() == OFSTBoolean ? FieldType::Boolean : FieldType::Integer;
                break;
            case OFTInteger64:
                info.type = FieldType::Integer;
                break;
            case OFTReal:
                info.type = FieldType::Double;
                break;
            case OFTDate:
            case OFTDateTime:
            case OFTTime:
                info.type = FieldType::Date;
                break;
            default:
                info.type = FieldType::String;
                break;
            }
            return info;
        }

        bool EqualsIgnoreCase(const std::string& a, const std::string& b)
        {
            return a.size() == b.size() &&
                   std::equal(a.begin(), a.end(), b.begin(),
                              [](const unsigned char x, const unsigned char y)
                              {
                                  return std::tolower(x) == std::tolower(y);
                              });
        }

        constexpr std::size_t kMaxWktExcerptBytes = 200;

        bool IsUndefinedGeoPackageSrs(
            GDALDataset& dataset, OGRLayer& layer, const GdalErrorScope& diagnostics)
        {
            const GDALDriver* driver = dataset.GetDriver();
            if (driver == nullptr ||
                std::string_view(driver->GetDescription()) != "GPKG")
            {
                return false;
            }

            const char* const layerName = layer.GetName();
            if (layerName == nullptr)
            {
                return false;
            }

            std::string escapedName(layerName);
            std::size_t quote = escapedName.find('\'');
            while (quote != std::string::npos)
            {
                escapedName.replace(quote, 1, "''");
                quote = escapedName.find('\'', quote + 2);
            }
            const std::string sql =
                "SELECT srs_id FROM gpkg_geometry_columns WHERE table_name = '" +
                escapedName + "'";
            const auto release = [&dataset](OGRLayer* result)
            {
                if (result != nullptr)
                {
                    dataset.ReleaseResultSet(result);
                }
            };
            CPLErrorReset();
            std::unique_ptr<OGRLayer, decltype(release)> result(
                dataset.ExecuteSQL(sql.c_str(), nullptr, nullptr), release);
            diagnostics.RethrowCaptureException();
            if (result == nullptr || CPLGetLastErrorType() >= CE_Failure)
            {
                throw CoreError("Cannot read GeoPackage layer SRS ID");
            }
            const OGRFeatureUniquePtr feature(result->GetNextFeature());
            diagnostics.RethrowCaptureException();
            if (CPLGetLastErrorType() >= CE_Failure)
            {
                throw CoreError("Cannot read GeoPackage layer SRS ID");
            }
            if (feature == nullptr)
            {
                return false;
            }
            const GIntBig srsId = feature->GetFieldAsInteger64(0);
            return srsId == -1 || srsId == 0;
        }

        std::string WktExcerpt(const std::string_view wkt)
        {
            if (wkt.size() <= kMaxWktExcerptBytes)
                return std::string(wkt);

            std::size_t length = kMaxWktExcerptBytes;
            while (length > 0 &&
                   (static_cast<unsigned char>(wkt[length]) & 0xC0) == 0x80)
            {
                --length;
            }
            return std::string(wkt.substr(0, length)) + "… (" +
                   std::to_string(wkt.size()) + " bytes total)";
        }
    }

    // ---------------------------------------------------------------- Layer

    class VectorLayer::Impl
    {
    public:
        Impl(GDALDataset& dataset, OGRLayer* layer, const bool writable)
            : _dataset(dataset), _layer(layer), _writable(writable)
        {
            const diagnostics::PerformanceScope scope(
                diagnostics::PerformanceOperation::LayerMetadataRead);
            if (const OGRFeatureDefn* defn = _layer->GetLayerDefn())
            {
                _fields.reserve(static_cast<std::size_t>(defn->GetFieldCount()));
                for (int i = 0; i < defn->GetFieldCount(); ++i)
                    _fields.push_back(ToFieldInfo(*defn->GetFieldDefn(i)));
            }
        }

        [[nodiscard]] mwg::Projection GetProjection() const
        {
            if (!_projection.has_value())
            {
                _projection = ReadProjection();
            }
            return *_projection;
        }

        /// Borrowed pointer, valid until the next call. Throws when the index is
        /// out of range or the feature cannot be read.
        ///
        /// Callers read several fields of the same feature in a row, so the most
        /// recently used feature is kept. Without it, reading five attributes of
        /// one feature would mean five reads from the file.
        [[nodiscard]] OGRFeature* GetFeature(const std::int64_t index) const
        {
            if (index < 0)
                throw CoreError("Feature index out of range: " + std::to_string(index));
            if (_cachedIndex == index && _cachedFeature) return _cachedFeature.get();

            EnsureFeatureIds();
            if (std::cmp_greater_equal(index, _featureIds.size()))
                throw CoreError("Feature index out of range: " + std::to_string(index));

            GdalEnvironment::ClearLastError();
            _cachedFeature.reset(_layer->GetFeature(_featureIds[static_cast<std::size_t>(index)]));
            _cachedIndex = _cachedFeature ? index : -1;
            if (!_cachedFeature)
            {
                std::string message = "Cannot read feature at index " + std::to_string(index);
                if (const std::string detail = GdalEnvironment::LastErrorMessage(); !detail.empty())
                    message += " (" + detail + ")";
                throw CoreError(message);
            }
            return _cachedFeature.get();
        }

        [[nodiscard]] OGRFeature* GetFeatureForEdit(const std::int64_t index) const
        {
            if (!_writable)
                throw CoreError("The dataset was not opened for update");

            return GetFeature(index);
        }

        void Save(OGRFeature* feature, const bool geometryChanged = false) const
        {
            GdalEnvironment::ClearLastError();
            const OGRErr result = _layer->SetFeature(feature);
            const GIntBig featureId = feature->GetFID();
            // The driver may coerce written values (for example truncate a DBF string), so the
            // in-memory feature no longer reflects storage even when the write succeeds.
            _cachedFeature.reset();
            _cachedIndex = -1;
            if (geometryChanged)
            {
                _extent.reset();
                _extentNeedsExactRecalculation = true;
            }
            if (result != OGRERR_NONE)
            {
                _featureIds.clear();
                _featureIdsValid = false;
                _featureCount.reset();
                GdalEnvironment::RethrowLogException();
                std::string message = "Cannot write feature " + std::to_string(featureId);
                if (const std::string detail = GdalEnvironment::LastErrorMessage(); !detail.empty())
                    message += " (" + detail + ")";
                throw CoreError(message);
            }
            if (geometryChanged)
                _storedExtentDirty = true;
            GdalEnvironment::RethrowLogException();
        }

        void FlushStoredExtent() const
        {
            if (!_storedExtentDirty)
                return;
            const GDALDriver* const driver = _dataset.GetDriver();
            const char* const driverName = driver != nullptr ? driver->GetDescription() : nullptr;
            if (driverName != nullptr &&
                (std::string_view(driverName) == "ESRI Shapefile" ||
                 std::string_view(driverName) == "GPKG"))
            {
                const char* const layerName = _layer->GetName();
                if (layerName == nullptr || layerName[0] == '\0')
                    throw CoreError("Cannot recompute stored extent for an unnamed layer");

                // The Shapefile and GPKG drivers treat the remainder of this statement as the
                // literal layer name, so it must not be quoted or escaped.
                const std::string sql = "RECOMPUTE EXTENT ON " + std::string(layerName);
                const auto releaseResult = [this](OGRLayer* result)
                {
                    if (result != nullptr)
                        _dataset.ReleaseResultSet(result);
                };
                GdalEnvironment::ClearLastError();
                const std::unique_ptr<OGRLayer, decltype(releaseResult)> result{
                    _dataset.ExecuteSQL(sql.c_str(), nullptr, nullptr), releaseResult};
                const CPLErr errorType = CPLGetLastErrorType();
                GdalEnvironment::RethrowLogException();
                if (errorType >= CE_Failure)
                {
                    throw CoreError("Geometry was written, but cannot recompute stored "
                                    "vector layer extent: " + GdalEnvironment::LastErrorMessage());
                }
            }
            _storedExtentDirty = false;
        }

        [[nodiscard]] std::int64_t FeatureCount() const
        {
            if (_featureIdsValid)
                return static_cast<std::int64_t>(_featureIds.size());
            if (_featureCount)
                return *_featureCount;

            const GDALDriver* const driver = _dataset.GetDriver();
            const char* const driverName = driver != nullptr ? driver->GetDescription() : nullptr;
            if (driverName != nullptr && std::string_view(driverName) == "ESRI Shapefile")
            {
                // The Shapefile driver's total includes deleted DBF records,
                // whereas GetNextFeature() (and therefore the index) skips them.
                EnsureFeatureIds();
                return static_cast<std::int64_t>(_featureIds.size());
            }

            GdalEnvironment::ClearLastError();
            const GIntBig count = _layer->GetFeatureCount(TRUE);
            if (count >= 0)
            {
                _featureCount = static_cast<std::int64_t>(count);
            }
            else
            {
                if (CPLGetLastErrorType() >= CE_Failure)
                {
                    throw CoreError("Cannot determine vector layer feature count: " +
                                    GdalEnvironment::LastErrorMessage());
                }
                EnsureFeatureIds();
            }
            return *_featureCount;
        }

        [[nodiscard]] Extent GetExtent() const
        {
            if (!_extent)
            {
                if (_extentNeedsExactRecalculation)
                {
                    _extent = ComputeExactExtent();
                    _extentNeedsExactRecalculation = false;
                }
                else
                {
                    GdalEnvironment::ClearLastError();
                    OGREnvelope envelope;
                    const OGRErr result = _layer->GetExtent(&envelope, TRUE);
                    GdalEnvironment::RethrowLogException();
                    if (result == OGRERR_NONE)
                    {
                        _extent = Extent{envelope.MinX, envelope.MinY, envelope.MaxX, envelope.MaxY};
                    }
                    else
                    {
                        const std::string detail = GdalEnvironment::LastErrorMessage();
                        const CPLErr errorType = CPLGetLastErrorType();
                        if (errorType >= CE_Failure)
                        {
                            std::string message = "Cannot determine vector layer extent";
                            if (!detail.empty())
                                message += ": " + detail;
                            throw CoreError(message);
                        }
                        _extent = ComputeExactExtent();
                    }
                }
            }
            return *_extent;
        }

        GDALDataset& _dataset;
        OGRLayer* _layer;
        bool _writable;
        std::vector<FieldInfo> _fields;

    private:
        friend struct detail::VectorLayerAccess;

        /// MapWinGIS addresses features by 0-based index; OGR addresses them by
        /// feature id, which is not the same thing: shapefile ids start at 0,
        /// GeoPackage ids at 1, and either can have gaps. Building the mapping
        /// costs one pass over the layer, so it is deferred until an indexed
        /// lookup actually happens, and the pass asks the driver for ids only.
        void EnsureFeatureIds() const
        {
            if (_featureIdsValid) return;

            // Keep expected diagnostics suppressed for the entire scan, not
            // just while SetIgnoredFields is configured.
            const GdalEnvironment::QuietScope quiet;
            const IgnoredFields ignoreScope(*_layer, _fields, true);

            _featureIds.clear();

            // Do not force a full count before scanning every feature for its
            // ID. Some drivers implement GetFeatureCount(TRUE) by scanning the
            // entire layer, which would make this index build perform two passes.
            // Reserve only when the driver can provide a count without forcing it.
            const GIntBig count = _layer->GetFeatureCount(FALSE);
            if (count > 0 && std::cmp_less_equal(count, _featureIds.max_size()))
            {
                _featureIds.reserve(static_cast<std::size_t>(count));
            }

            _layer->ResetReading();
            const ReadingReset readingReset{*_layer};
            while (const OGRFeatureUniquePtr feature{ReadNextFeature(*_layer)})
            {
                if (std::cmp_greater_equal(
                        _featureIds.size(), std::numeric_limits<std::int64_t>::max()))
                {
                    throw CoreError("Vector layer feature count is out of range");
                }
                _featureIds.push_back(feature->GetFID());
            }

            _featureCount = static_cast<std::int64_t>(_featureIds.size());
            _featureIdsValid = true;
        }

        [[nodiscard]] Extent ComputeExactExtent() const
        {
            OGRLayer& layer = *_layer;
            const IgnoredFields ignoreScope(layer, _fields, false);
            layer.ResetReading();
            const ReadingReset readingReset{layer};

            std::optional<Extent> extent;
            while (const OGRFeatureUniquePtr feature{ReadNextFeature(layer)})
            {
                const OGRGeometry* geometry = feature->GetGeometryRef();
                if (geometry == nullptr || geometry->IsEmpty())
                    continue;

                OGREnvelope envelope;
                geometry->getEnvelope(&envelope);
                const Extent featureExtent{
                    envelope.MinX, envelope.MinY, envelope.MaxX, envelope.MaxY};
                extent = extent ? extent->Union(featureExtent) : featureExtent;
            }
            return extent.value_or(Extent{});
        }

        /// Skips attributes and optionally geometry, then restores the layer.
        class IgnoredFields
        {
        public:
            IgnoredFields(OGRLayer& layer, const std::vector<FieldInfo>& fields,
                          const bool ignoreGeometry)
                : _layer(layer)
            {
                std::vector<const char*> ignored;
                ignored.reserve(fields.size() + 2);
                for (const FieldInfo& field : fields) ignored.push_back(field.name.c_str());
                if (ignoreGeometry)
                    ignored.push_back("OGR_GEOMETRY");
                ignored.push_back(nullptr);

                _applied = _layer.SetIgnoredFields(ignored.data()) == OGRERR_NONE;
            }

            ~IgnoredFields()
            {
                if (_applied) _layer.SetIgnoredFields(nullptr);
            }

            IgnoredFields(const IgnoredFields&) = delete;
            IgnoredFields& operator=(const IgnoredFields&) = delete;

        private:
            OGRLayer& _layer;
            bool _applied = false;
        };

        mutable std::vector<GIntBig> _featureIds;
        mutable bool _featureIdsValid = false;
        mutable OGRFeatureUniquePtr _cachedFeature;
        mutable std::int64_t _cachedIndex = -1;
        mutable std::optional<std::int64_t> _featureCount;
        mutable std::optional<Extent> _extent;
        [[nodiscard]] mwg::Projection ReadProjection() const;
        mutable std::optional<mwg::Projection> _projection;
        mutable bool _extentNeedsExactRecalculation = false;
        mutable bool _storedExtentDirty = false;
    };

    const OGRFeatureDefn& detail::VectorLayerAccess::FeatureDefinition(
        const VectorLayer& layer)
    {
        const OGRFeatureDefn* const definition =
            layer._impl->_layer->GetLayerDefn();
        if (definition == nullptr)
        {
            throw CoreError("Cannot read vector layer feature definition");
        }
        return *definition;
    }

    std::int64_t detail::VectorLayerAccess::ForEachGeometry(
        const VectorLayer& layer,
        const std::function<void(OGRFeature&, const OGRGeometry&)>& callback,
        Extent* extent,
        const Extent* spatialFilter,
        const bool readAttributes)
    {
        OGRLayer& ogrLayer = *layer._impl->_layer;
        GIntBig unfilteredFeatureCount = -1;
        if (spatialFilter != nullptr &&
            diagnostics::PerformanceDiagnostics::IsEnabled() &&
            detail::VectorLayerAccess::HasFastSpatialFilter(layer))
        {
            const GDALDriver* const driver =
                layer._impl->_dataset.GetDriver();
            const char* const driverName =
                driver != nullptr ? driver->GetDescription() : nullptr;
            // The Shapefile total can include deleted DBF records that OGR
            // iteration never returns.
            if (driverName == nullptr ||
                std::string_view(driverName) != "ESRI Shapefile")
            {
                GdalEnvironment::ClearLastError();
                unfilteredFeatureCount = ogrLayer.GetFeatureCount(FALSE);
                GdalEnvironment::RethrowLogException();
            }
        }

        struct SpatialFilterReset final
        {
            explicit SpatialFilterReset(OGRLayer& source, const int field)
                : layer(source), geometryField(field)
            {
            }

            ~SpatialFilterReset()
            {
                if (!applied)
                {
                    return;
                }
                try
                {
                    Restore();
                }
                catch (...)
                {
                    // An original exception is already in flight; normal
                    // completion checks restoration and propagates its error.
                }
            }

            void Restore()
            {
                if (!applied)
                {
                    return;
                }
                GdalEnvironment::ClearLastError();
                const OGRErr result =
                    layer.SetSpatialFilter(geometryField, previous.get());
                GdalEnvironment::RethrowLogException();
                if (result != OGRERR_NONE)
                {
                    std::string message = "Cannot restore vector layer spatial filter";
                    if (const std::string detail = GdalEnvironment::LastErrorMessage();
                        !detail.empty())
                    {
                        message += ": " + detail;
                    }
                    throw CoreError(message);
                }
                applied = false;
            }

            OGRLayer& layer;
            int geometryField;
            OGRGeometryUniquePtr previous;
            bool applied = false;
        } spatialFilterReset{ogrLayer, ogrLayer.GetGeomFieldFilter()};

        if (spatialFilter != nullptr)
        {
            GdalEnvironment::ClearLastError();
            if (const OGRGeometry* previous = ogrLayer.GetSpatialFilter();
                previous != nullptr)
            {
                spatialFilterReset.previous.reset(previous->clone());
                if (spatialFilterReset.previous == nullptr)
                {
                    throw std::bad_alloc();
                }
            }
            GdalEnvironment::RethrowLogException();

            // Arm restoration before applying: some drivers may mutate their
            // filter state before returning an error.
            spatialFilterReset.applied = true;
            GdalEnvironment::ClearLastError();
            const OGRErr result = ogrLayer.SetSpatialFilterRect(
                    spatialFilterReset.geometryField,
                    spatialFilter->xMin,
                    spatialFilter->yMin,
                    spatialFilter->xMax,
                    spatialFilter->yMax);
            GdalEnvironment::RethrowLogException();
            if (result != OGRERR_NONE)
            {
                std::string message = "Cannot apply vector layer spatial filter";
                if (const std::string detail = GdalEnvironment::LastErrorMessage();
                    !detail.empty())
                {
                    message += ": " + detail;
                }
                throw CoreError(message);
            }
        }

        std::optional<VectorLayer::Impl::IgnoredFields> ignoredFields;
        if (!readAttributes)
        {
            ignoredFields.emplace(
                ogrLayer, layer._impl->_fields, false);
        }
        ogrLayer.ResetReading();
        const ReadingReset readingReset{ogrLayer};

        std::optional<Extent> computedExtent;
        std::int64_t count = 0;
        while (true)
        {
            OGRFeatureUniquePtr feature;
            {
                const diagnostics::PerformanceScope scope(
                    diagnostics::PerformanceOperation::FeatureGeometryRead);
                feature = ReadNextFeature(ogrLayer);
            }
            if (feature == nullptr)
            {
                break;
            }

            if (count == std::numeric_limits<std::int64_t>::max())
            {
                throw CoreError("Vector layer feature count is out of range");
            }
            ++count;
            diagnostics::PerformanceDiagnostics::IncrementCounter(
                diagnostics::PerformanceCounter::FeaturesProcessed);
            const OGRGeometry* geometry = feature->GetGeometryRef();
            if (geometry != nullptr && !geometry->IsEmpty())
            {
                diagnostics::PerformanceDiagnostics::IncrementCounter(
                    diagnostics::PerformanceCounter::GeometriesLoaded);
                if (extent != nullptr)
                {
                    OGREnvelope envelope;
                    geometry->getEnvelope(&envelope);
                    const Extent featureExtent{
                        envelope.MinX, envelope.MinY, envelope.MaxX, envelope.MaxY};
                    computedExtent = computedExtent
                        ? computedExtent->Union(featureExtent)
                        : featureExtent;
                }
                callback(*feature, *geometry);
            }
        }
        if (extent != nullptr)
        {
            *extent = computedExtent.value_or(Extent{});
            if (spatialFilter == nullptr)
            {
                layer._impl->_extent = *extent;
                layer._impl->_extentNeedsExactRecalculation = false;
            }
        }
        if (spatialFilter == nullptr)
        {
            layer._impl->_featureCount = count;
        }
        else if (unfilteredFeatureCount >= count)
        {
            diagnostics::PerformanceDiagnostics::IncrementCounter(
                diagnostics::PerformanceCounter::FeaturesSkippedOutsideViewport,
                unfilteredFeatureCount - count);
        }
        spatialFilterReset.Restore();
        return count;
    }

    bool detail::VectorLayerAccess::HasFastExtent(const VectorLayer& layer)
    {
        return layer._impl->_layer->TestCapability(OLCFastGetExtent) != FALSE;
    }

    bool detail::VectorLayerAccess::HasFastSpatialFilter(const VectorLayer& layer)
    {
        OGRLayer& ogrLayer = *layer._impl->_layer;
        const OGRFeatureDefn* definition = ogrLayer.GetLayerDefn();
        return definition != nullptr &&
               definition->GetGeomFieldCount() == 1 &&
               ogrLayer.TestCapability(OLCFastSpatialFilter) != FALSE;
    }

    VectorLayer::VectorLayer(std::unique_ptr<Impl> impl)
        : _impl(std::move(impl))
    {
    }

    VectorLayer::~VectorLayer() = default;

    std::string VectorLayer::Name() const
    {
        const char* name = _impl->_layer->GetName();
        return name != nullptr ? name : std::string{};
    }

    ShapeType VectorLayer::Type() const
    {
        return ToShapeType(_impl->_layer->GetGeomType());
    }

    std::int64_t VectorLayer::FeatureCount() const
    {
        return _impl->FeatureCount();
    }

    Extent VectorLayer::GetExtent() const
    {
        return _impl->GetExtent();
    }

    int VectorLayer::FieldCount() const
    {
        return static_cast<int>(_impl->_fields.size());
    }

    const std::vector<FieldInfo>& VectorLayer::Fields() const
    {
        return _impl->_fields;
    }

    const FieldInfo& VectorLayer::Field(const int index) const
    {
        if (index < 0 || index >= FieldCount())
            throw CoreError("Field index out of range: " + std::to_string(index));
        return _impl->_fields[static_cast<std::size_t>(index)];
    }

    int VectorLayer::FieldIndex(const std::string& name) const
    {
        for (std::size_t i = 0; i < _impl->_fields.size(); ++i)
        {
            if (EqualsIgnoreCase(_impl->_fields[i].name, name)) return static_cast<int>(i);
        }
        return -1;
    }

    Projection VectorLayer::Impl::ReadProjection() const
    {
        const GdalErrorScope diagnostics;
        CPLErrorReset();
        const OGRSpatialReference* srs = _layer->GetSpatialRef();
        diagnostics.RethrowCaptureException();
        if (CPLGetLastErrorType() >= CE_Failure)
        {
            throw CoreError("Cannot read vector layer spatial reference");
        }
        if (srs == nullptr ||
            IsUndefinedGeoPackageSrs(_dataset, *_layer, diagnostics))
        {
            return {};
        }

        char* wkt = nullptr;
        static constexpr const char* options[] = {"FORMAT=WKT2_2019", nullptr};
        const OGRErr exported = srs->exportToWkt(&wkt, options);
        const std::unique_ptr<char, decltype([](char* text) { CPLFree(text); })> text(wkt);
        diagnostics.RethrowCaptureException();
        if (exported != OGRERR_NONE || text == nullptr)
        {
            throw CoreError("Cannot export vector layer projection");
        }

        const std::optional<mwg::Projection> projection =
            mwg::Projection::TryFromWkt(
                detail::AddCoordinateMetadata(text.get(), srs->GetCoordinateEpoch()));
        if (!projection.has_value())
        {
            throw CoreError("Cannot read vector layer projection");
        }
        return *projection;
    }

    Projection VectorLayer::Projection() const
    {
        return _impl->GetProjection();
    }

    bool VectorLayer::IsCellNull(const int fieldIndex, const std::int64_t featureIndex) const
    {
        ValidateField(fieldIndex);
        const OGRFeature* feature = _impl->GetFeature(featureIndex);
        return !feature->IsFieldSetAndNotNull(fieldIndex);
    }

    std::string VectorLayer::CellString(const int fieldIndex, const std::int64_t featureIndex) const
    {
        ValidateField(fieldIndex);
        const OGRFeature* feature = _impl->GetFeature(featureIndex);
        if (!feature->IsFieldSetAndNotNull(fieldIndex)) return {};

        const char* value = feature->GetFieldAsString(fieldIndex);
        return value != nullptr ? value : std::string{};
    }

    std::optional<double> VectorLayer::CellDouble(const int fieldIndex, const std::int64_t featureIndex) const
    {
        ValidateField(fieldIndex);
        const OGRFeature* feature = _impl->GetFeature(featureIndex);
        if (!feature->IsFieldSetAndNotNull(fieldIndex)) return std::nullopt;
        return feature->GetFieldAsDouble(fieldIndex);
    }

    std::optional<std::int64_t> VectorLayer::CellInteger(const int fieldIndex, const std::int64_t featureIndex) const
    {
        ValidateField(fieldIndex);
        const OGRFeature* feature = _impl->GetFeature(featureIndex);
        if (!feature->IsFieldSetAndNotNull(fieldIndex)) return std::nullopt;
        return static_cast<std::int64_t>(feature->GetFieldAsInteger64(fieldIndex));
    }

    std::string VectorLayer::GeometryWkt(const std::int64_t featureIndex) const
    {
        const OGRFeature* feature = _impl->GetFeature(featureIndex);

        const OGRGeometry* geometry = feature->GetGeometryRef();
        if (geometry == nullptr) return {};

        char* wkt = nullptr;
        if (geometry->exportToWkt(&wkt, wkbVariantIso) != OGRERR_NONE || wkt == nullptr)
        {
            CPLFree(wkt);
            return {};
        }

        std::string result(wkt);
        CPLFree(wkt);
        return result;
    }

    Extent VectorLayer::GeometryExtent(const std::int64_t featureIndex) const
    {
        const OGRFeature* feature = _impl->GetFeature(featureIndex);

        const OGRGeometry* geometry = feature->GetGeometryRef();
        if (geometry == nullptr || geometry->IsEmpty()) return {};

        OGREnvelope envelope;
        geometry->getEnvelope(&envelope);
        return {envelope.MinX, envelope.MinY, envelope.MaxX, envelope.MaxY};
    }

    bool VectorLayer::IsWritable() const
    {
        return _impl->_writable;
    }

    void VectorLayer::ValidateField(const int fieldIndex) const
    {
        if (fieldIndex < 0 || fieldIndex >= FieldCount())
            throw CoreError("Field index out of range: " + std::to_string(fieldIndex));
    }

    void VectorLayer::SetCellString(const int fieldIndex, const std::int64_t featureIndex,
                                    const std::string& value)
    {
        ValidateField(fieldIndex);
        OGRFeature* feature = _impl->GetFeatureForEdit(featureIndex);
        feature->SetField(fieldIndex, value.c_str());
        _impl->Save(feature);
    }

    void VectorLayer::SetCellDouble(const int fieldIndex, const std::int64_t featureIndex,
                                    const double value)
    {
        ValidateField(fieldIndex);
        OGRFeature* feature = _impl->GetFeatureForEdit(featureIndex);
        feature->SetField(fieldIndex, value);
        _impl->Save(feature);
    }

    void VectorLayer::SetCellInteger(const int fieldIndex, const std::int64_t featureIndex,
                                     const std::int64_t value)
    {
        ValidateField(fieldIndex);
        OGRFeature* feature = _impl->GetFeatureForEdit(featureIndex);
        feature->SetField(fieldIndex, static_cast<GIntBig>(value));
        _impl->Save(feature);
    }

    void VectorLayer::SetCellNull(const int fieldIndex, const std::int64_t featureIndex)
    {
        ValidateField(fieldIndex);
        OGRFeature* feature = _impl->GetFeatureForEdit(featureIndex);
        feature->SetFieldNull(fieldIndex);
        _impl->Save(feature);
    }

    void VectorLayer::SetGeometryWkt(const std::int64_t featureIndex, const std::string& wkt)
    {
        OGRFeature* feature = _impl->GetFeatureForEdit(featureIndex);

        OGRGeometry* parsed = nullptr;
        const char* text = wkt.c_str();
        if (OGRGeometryFactory::createFromWkt(&text, _impl->_layer->GetSpatialRef(), &parsed) != OGRERR_NONE ||
            parsed == nullptr)
        {
            throw CoreError("Cannot parse WKT: " + WktExcerpt(wkt));
        }

        if (feature->SetGeometryDirectly(parsed) != OGRERR_NONE)
            throw CoreError("Cannot assign geometry to feature");

        _impl->Save(feature, true);
    }

    // -------------------------------------------------------------- Dataset

    class VectorDataset::Impl
    {
    public:
        Impl(GDALDatasetUniquePtr dataset, std::filesystem::path path, const bool writable)
            : _dataset(std::move(dataset)), _path(std::move(path)), _writable(writable)
        {
            const int count = _dataset->GetLayerCount();
            _layers.reserve(static_cast<std::size_t>(count));
            for (int i = 0; i < count; ++i)
            {
                OGRLayer* layer = _dataset->GetLayer(i);
                _layers.push_back(std::unique_ptr<VectorLayer>(
                    new VectorLayer(std::make_unique<VectorLayer::Impl>(*_dataset, layer, writable))));
            }
        }

        GDALDatasetUniquePtr _dataset;
        std::filesystem::path _path;
        bool _writable;
        std::vector<std::unique_ptr<VectorLayer>> _layers;
    };

    VectorDataset::VectorDataset(std::unique_ptr<Impl> impl)
        : _impl(std::move(impl))
    {
    }

    VectorDataset::~VectorDataset() = default;

    std::unique_ptr<VectorDataset> VectorDataset::TryOpen(const std::filesystem::path& path,
                                                          const OpenMode mode)
    {
        const diagnostics::PerformanceScope scope(
            diagnostics::PerformanceOperation::DatasetOpen);
        GdalEnvironment::Initialize();
        GdalEnvironment::ClearLastError();

        const bool writable = mode == OpenMode::Update;
        const unsigned int flags =
            GDAL_OF_VECTOR | GDAL_OF_VERBOSE_ERROR | (writable ? GDAL_OF_UPDATE : GDAL_OF_READONLY);

        GDALDatasetUniquePtr dataset(
            GDALDataset::Open(ToUtf8(path).c_str(), flags, nullptr, nullptr, nullptr));

        if (!dataset) return nullptr;
        return std::unique_ptr<VectorDataset>(
            new VectorDataset(std::make_unique<Impl>(std::move(dataset), path, writable)));
    }

    std::unique_ptr<VectorDataset> VectorDataset::Open(const std::filesystem::path& path,
                                                       const OpenMode mode)
    {
        if (std::unique_ptr<VectorDataset> dataset = TryOpen(path, mode)) return dataset;

        std::string message = "Cannot open vector data source: " + ToUtf8(path);
        if (const std::string detail = GdalEnvironment::LastErrorMessage(); !detail.empty())
            message += " (" + detail + ")";
        throw OpenFailed(message);
    }

    bool VectorDataset::IsWritable() const
    {
        return _impl->_writable;
    }

    void VectorDataset::Flush()
    {
        for (const auto& layer : _impl->_layers)
            layer->_impl->FlushStoredExtent();
        GdalEnvironment::ClearLastError();
        const CPLErr result = _impl->_dataset->FlushCache(false);
        GdalEnvironment::RethrowLogException();
        if (result != CE_None)
        {
            std::string message = "Cannot flush vector data source: " + ToUtf8(_impl->_path);
            if (const std::string detail = GdalEnvironment::LastErrorMessage(); !detail.empty())
                message += " (" + detail + ")";
            throw CoreError(message);
        }
    }

    std::string VectorDataset::DriverName() const
    {
        GDALDriver* driver = _impl->_dataset->GetDriver();
        if (driver == nullptr) return {};
        const char* name = driver->GetDescription();
        return name != nullptr ? name : std::string{};
    }

    std::filesystem::path VectorDataset::Path() const
    {
        return _impl->_path;
    }

    int VectorDataset::LayerCount() const
    {
        return static_cast<int>(_impl->_layers.size());
    }

    VectorLayer& VectorDataset::Layer(const int index) const
    {
        if (index < 0 || index >= LayerCount())
            throw CoreError("Layer index out of range: " + std::to_string(index));
        return *_impl->_layers[static_cast<std::size_t>(index)];
    }

    VectorLayer* VectorDataset::LayerByName(const std::string& name) const
    {
        for (const std::unique_ptr<VectorLayer>& layer : _impl->_layers)
        {
            if (EqualsIgnoreCase(layer->Name(), name)) return layer.get();
        }
        return nullptr;
    }
}
