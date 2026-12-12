/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#include <algorithm>
#include <memory>
#include <optional>
#include <cctype>
#include <cstring>
#include <string>
#include <vector>

#include "coordstransformer.h"
#include "gdal_raii.h"
#include "stringutil.h"
#include "gdal_priv.h"
#include "gdal_utils.h"
#include "ogrsf_frmts.h"
#include "ogr_spatialref.h"
#include "cpl_conv.h"
#include "cpl_vsi.h"

#include "vector_query.h"
#include "raster_cache.h"
#include "exceptions.h"
#include "logger.h"
#include "json.h"

namespace ddb
{

    namespace
    {

        struct FormatSpec
        {
            const char *driver;
            const char *vsiExt;
            const char *layerCreationOpts; // RFC7946=YES etc.
        };

        FormatSpec resolveOutputFormat(const std::string &fmt)
        {
            const std::string f = str::toLowerCopy(fmt);
            if (f.empty() || f == "geojson" || f == "json")
                return {"GeoJSON", "geojson", "RFC7946=YES"};
            if (f == "gml")
                return {"GML", "gml", nullptr};
            throw InvalidArgsException("Unsupported output format: " + fmt);
        }

        OGRLayer *findLayer(GDALDataset *ds, const std::string &name)
        {
            if (!name.empty()) {
                OGRLayer *l = ds->GetLayerByName(name.c_str());
                if (!l)
                    throw InvalidArgsException("Layer not found: " + name);
                return l;
            }
            if (ds->GetLayerCount() == 0)
                throw InvalidArgsException("Vector has no layers");
            return ds->GetLayer(0);
        }

        std::string geomTypeName(OGRwkbGeometryType t)
        {
            return OGRGeometryTypeToName(t) ? OGRGeometryTypeToName(t) : "Unknown";
        }

        std::string srsAuthCode(const OGRSpatialReference *srs)
        {
            if (!srs) return "";
            const char *authName = srs->GetAuthorityName(nullptr);
            const char *authCode = srs->GetAuthorityCode(nullptr);
            if (authName && authCode)
                return std::string(authName) + ":" + authCode;
            char *wkt = nullptr;
            srs->exportToWkt(&wkt);
            return takeGdalString(wkt);
        }

        json layerToJson(OGRLayer *layer, bool includeFields)
        {
            json lj;
            lj["name"] = layer->GetName();
            lj["geometryType"] = geomTypeName(layer->GetGeomType());

            const OGRSpatialReference *sr = layer->GetSpatialRef();
            lj["srs"] = srsAuthCode(sr);

            OGREnvelope env;
            if (layer->GetExtent(&env, TRUE) == OGRERR_NONE)
                lj["extent"] = {env.MinX, env.MinY, env.MaxX, env.MaxY};
            else
                lj["extent"] = nullptr;

            const GIntBig cnt = layer->GetFeatureCount(FALSE);
            lj["featureCount"] = static_cast<long long>(cnt);

            if (includeFields) {
                json fields = json::array();
                OGRFeatureDefn *defn = layer->GetLayerDefn();
                const int n = defn->GetFieldCount();
                for (int i = 0; i < n; i++) {
                    OGRFieldDefn *fd = defn->GetFieldDefn(i);
                    json fj;
                    fj["name"] = fd->GetNameRef();
                    fj["type"] = OGRFieldDefn::GetFieldTypeName(fd->GetType());
                    fj["width"] = fd->GetWidth();
                    fj["precision"] = fd->GetPrecision();
                    fields.push_back(fj);
                }
                lj["fields"] = fields;
            }
            return lj;
        }

    } // anonymous namespace

    // ---------------------------------------------------------------------

    namespace
    {
        // A layer of a cached vector dataset; clears the filters set on it when done, so
        // the next user of the dataset starts clean
        class LayerScope
        {
            DatasetLease dataset_;
            OGRLayer *layer_ = nullptr;

        public:
            LayerScope(const std::string &vectorPath, const std::string &layerName)
                : dataset_(RasterCache::instance().acquireVectorDataset(vectorPath))
            {
                layer_ = findLayer(GDALDataset::FromHandle(dataset_->handle()), layerName);
            }
            ~LayerScope()
            {
                // Clearing a filter cannot fail, and a destructor could not report it
                layer_->SetSpatialFilter(nullptr);
                layer_->SetAttributeFilter(nullptr);
                layer_->ResetReading();
            }
            LayerScope(const LayerScope &) = delete;
            LayerScope &operator=(const LayerScope &) = delete;

            GDALDatasetH dataset() const { return dataset_->handle(); }
            OGRLayer *operator->() const { return layer_; }
            OGRLayer *get() const { return layer_; }
        };

        // query.bbox in the layer's SRS (corners reprojected from query.bboxSrs)
        std::optional<OGREnvelope> layerFilterRect(OGRLayer *layer, const VectorQuery &query)
        {
            if (!query.bbox)
                return std::nullopt;

            const std::string requestedSrs = query.bboxSrs.empty() ? std::string("EPSG:4326") : query.bboxSrs;
            OGREnvelope rect;
            rect.MinX = (*query.bbox)[0];
            rect.MinY = (*query.bbox)[1];
            rect.MaxX = (*query.bbox)[2];
            rect.MaxY = (*query.bbox)[3];

            const OGRSpatialReference *layerSrsRef = layer->GetSpatialRef();
            if (!layerSrsRef)
                return rect;

            // GetSpatialRef() returns a const pointer (GDAL >= 3.x); take a mutable copy so
            // we can normalize the axis mapping strategy without mutating the dataset's
            // shared SRS object.
            OGRSpatialReference layerSrs(*layerSrsRef);
            const SrsPtr reqSrs = srsFromUserInput(requestedSrs.c_str());
            if (!reqSrs)
                throw InvalidArgsException("Invalid SRS: " + requestedSrs);
            layerSrs.SetAxisMappingStrategy(OAMS_TRADITIONAL_GIS_ORDER);
            if (srsOf(reqSrs).IsSame(&layerSrs))
                return rect;

            const auto t = CoordsTransformer::tryCreate(srsOf(reqSrs), layerSrs);
            if (!t)
                throw GDALException("Cannot create bbox coordinate transformation from " + requestedSrs +
                                    " to layer SRS");
            // Transform all 4 corners
            double xs[4] = {rect.MinX, rect.MaxX, rect.MaxX, rect.MinX};
            double ys[4] = {rect.MinY, rect.MinY, rect.MaxY, rect.MaxY};
            if (!t->tryTransform(4, xs, ys))
                throw GDALException("bbox coordinate transformation failed (" + requestedSrs +
                                    " -> layer SRS); refusing to apply the bbox in the wrong CRS.");
            rect.MinX = *std::min_element(xs, xs + 4);
            rect.MaxX = *std::max_element(xs, xs + 4);
            rect.MinY = *std::min_element(ys, ys + 4);
            rect.MaxY = *std::max_element(ys, ys + 4);
            return rect;
        }

        // "<column> IN (1,2,3)" selecting query.fids, or "" for every feature
        std::string fidPredicate(const VectorQuery &query, const std::string &column)
        {
            if (query.fids.empty())
                return "";
            std::string in;
            for (const auto fid : query.fids)
                in += (in.empty() ? "" : ",") + std::to_string(fid);
            return column + " IN (" + in + ")";
        }

        // The attribute filter of query: its feature ids and its where expression
        std::string attributeFilter(const VectorQuery &query, const std::string &fidColumn)
        {
            const std::string fids = fidPredicate(query, fidColumn);
            if (query.where.empty())
                return fids;
            if (fids.empty())
                return "(" + query.where + ")";
            return fids + " AND (" + query.where + ")";
        }

        // Identifier quoted for SQL: between double quotes, embedded quotes doubled
        std::string quoteIdentifier(const std::string &name)
        {
            std::string quoted = "\"";
            for (const char c : name)
            {
                if (c == '"')
                    quoted.push_back('"');
                quoted.push_back(c);
            }
            return quoted + "\"";
        }

        // The result of an SQL statement (SQLite dialect, which reads any OGR data source) on a dataset,
        // released with it
        class SqlResult
        {
            GDALDataset *dataset_;
            OGRLayer *layer_;

        public:
            SqlResult(GDALDataset *dataset, const std::string &sql, const std::string &what) : dataset_(dataset)
            {
                CPLErrorReset();
                layer_ = dataset_->ExecuteSQL(sql.c_str(), nullptr, "SQLITE");
                if (layer_ == nullptr)
                    throw GDALException("Cannot read " + what + ": " + CPLGetLastErrorMsg());
            }
            ~SqlResult() { dataset_->ReleaseResultSet(layer_); }
            SqlResult(const SqlResult &) = delete;
            SqlResult &operator=(const SqlResult &) = delete;

            OGRLayer *operator->() const { return layer_; }
        };

        // The features a query selects, in the order of their ids: those of its attribute filter (feature ids
        // and where) and, when it has a box, whose geometry intersects the box. Its count and its pages read
        // this one selection, so the pages of a query partition what it counts.
        //
        // One SQL statement applies the attribute filter and the order. The box is the spatial filter of its
        // result: the spatial index of a GeoPackage finds the candidates in the statement, whose envelope
        // meets the box, and the geometry of each candidate decides (OGRLayer::FilterGeometry). That test
        // runs on the rows of the statement (the SQL of a GeoPackage has an exact geometry predicate only
        // when GDAL has SpatiaLite), so the offset and the length of a page with a box are counted in the
        // features that pass it, not in the statement: a page cut from the candidates would come short, and
        // a client that reads as many as the count would miss the last features.
        class Selection
        {
            GDALDataset *dataset_;
            OGRLayer *layer_;
            std::string what_;
            std::string table_;
            std::string fidName_;   // the FID column of the layer, unquoted
            std::string fid_;       // the same, quoted for SQL
            std::string geometry_;  // the geometry column, quoted, or "" for none
            std::string where_;     // " WHERE ..." or ""
            std::optional<OGREnvelope> box_;

            // Calls visit(id) for each selected feature from the skip-th one on, in id order, until it returns
            // false or the selection ends
            template <typename Visit>
            void forEach(int64_t skip, int64_t take, Visit &&visit) const
            {
                std::string sql = "SELECT " + fid_ + (box_ && !geometry_.empty() ? ", " + geometry_ : "") +
                                  " FROM " + table_ + where_ + " ORDER BY " + fid_;
                // Without a box every feature of the statement is selected: SQL pages it
                if (!box_)
                {
                    sql += " LIMIT " + std::to_string(take > 0 ? take : -1) + " OFFSET " + std::to_string(skip);
                    skip = 0;
                }
                SqlResult result(dataset_, sql, what_);
                if (box_ && result->SetSpatialFilterRect(box_->MinX, box_->MinY, box_->MaxX, box_->MaxY) !=
                                OGRERR_NONE)
                    throw GDALException("Cannot filter " + what_ + " by a box: " + CPLGetLastErrorMsg());
                // The id: the FID of the result, unless the statement left the column as a field
                const int fidField = result->GetLayerDefn()->GetFieldIndex(fidName_.c_str());

                CPLErrorReset();
                int64_t seen = 0;
                for (OGRFeatureUniquePtr f(result->GetNextFeature()); f; f.reset(result->GetNextFeature()))
                {
                    if (seen++ < skip)
                        continue;
                    if (!visit(fidField >= 0 ? f->GetFieldAsInteger64(fidField) : f->GetFID()))
                        break;
                }
                // A failed step ends the reading like its end
                if (CPLGetLastErrorType() == CE_Failure)
                    throw GDALException("Cannot read " + what_ + ": " + CPLGetLastErrorMsg());
            }

        public:
            Selection(const LayerScope &layer, const VectorQuery &query, const std::string &vectorPath)
                : dataset_(GDALDataset::FromHandle(layer.dataset())), layer_(layer.get()),
                  table_(quoteIdentifier(layer->GetName())), box_(layerFilterRect(layer.get(), query))
            {
                const char *fidColumn = layer->GetFIDColumn();
                fidName_ = fidColumn != nullptr && *fidColumn != '\0' ? fidColumn : "rowid";
                fid_ = fidName_ == "rowid" ? fidName_ : quoteIdentifier(fidName_);
                const char *geometryColumn = layer->GetGeometryColumn();
                if (geometryColumn != nullptr && *geometryColumn != '\0')
                    geometry_ = quoteIdentifier(geometryColumn);
                const std::string filter = attributeFilter(query, fid_);
                if (!filter.empty())
                    where_ = " WHERE " + filter;
                what_ = "the features of " + vectorPath + (filter.empty() ? std::string() : " with " + filter);
            }

            const std::string &table() const { return table_; }
            const std::string &fid() const { return fid_; }

            // Ids of the selected features startIndex .. startIndex + maxFeatures - 1 (maxFeatures 0: to the end)
            std::vector<int64_t> ids(int64_t startIndex, int64_t maxFeatures) const
            {
                std::vector<int64_t> ids;
                forEach(startIndex, maxFeatures, [&](int64_t id) {
                    ids.push_back(id);
                    return maxFeatures <= 0 || static_cast<int64_t>(ids.size()) < maxFeatures;
                });
                return ids;
            }

            int64_t count() const
            {
                if (box_)
                {
                    int64_t n = 0;
                    forEach(0, 0, [&](int64_t) {
                        ++n;
                        return true;
                    });
                    return n;
                }
                // Without a filter it selects the whole layer, whose count a GeoPackage keeps
                if (where_.empty())
                {
                    const auto n = static_cast<int64_t>(layer_->GetFeatureCount(TRUE));
                    if (n < 0)
                        throw GDALException("Cannot count " + what_ + ": " + CPLGetLastErrorMsg());
                    return n;
                }
                // Without a box SQL counts the statement itself
                SqlResult result(dataset_, "SELECT COUNT(*) FROM " + table_ + where_, what_);
                const OGRFeatureUniquePtr row(result->GetNextFeature());
                if (!row)
                    throw GDALException("Cannot count " + what_ + ": " + CPLGetLastErrorMsg());
                return row->GetFieldAsInteger64(0);
            }
        };
    } // namespace

    std::string queryVector(const std::string &vectorPath, const VectorQuery &query)
    {
        if (vectorPath.empty())
            throw InvalidArgsException("queryVector: vectorPath empty");
        if (query.maxFeatures < 0)
            throw InvalidArgsException("queryVector: maxFeatures < 0");
        if (query.startIndex < 0)
            throw InvalidArgsException("queryVector: startIndex < 0");

        const FormatSpec fmt = resolveOutputFormat(query.outputFormat);
        LayerScope layer(vectorPath, query.layerName);
        const std::string layerName = layer->GetName();

        // Build GDALVectorTranslate options for selected layer + paging.
        const VsiMemFile out = VsiMemFile::unique("ddb-vquery-", std::string(".") + fmt.vsiExt);

        // A layer without an SRS (a local CAD drawing) cannot be
        // reprojected: return its own coordinates, as plain GeoJSON (RFC 7946
        // mandates WGS84, so its layer option is not applied either).
        const bool layerHasSrs = layer->GetSpatialRef() != nullptr;

        std::vector<std::string> argStore;
        argStore.emplace_back("-f"); argStore.emplace_back(fmt.driver);
        if (layerHasSrs) {
            argStore.emplace_back("-t_srs"); argStore.emplace_back("EPSG:4326");
        }
        if (fmt.layerCreationOpts && layerHasSrs) {
            argStore.emplace_back("-lco");
            argStore.emplace_back(fmt.layerCreationOpts);
        }
        // Feature ids are the source FIDs, not the position in this page
        argStore.emplace_back("-preserve_fid");
        // The page is the run of the selection that starts at startIndex, written by its ids in id order:
        // what it holds was decided by the selection, box included, before it was cut
        const Selection selection(layer, query, vectorPath);
        std::string ids;
        for (const int64_t id : selection.ids(query.startIndex, query.maxFeatures))
            ids += (ids.empty() ? "" : ",") + std::to_string(id);
        const std::string sql = "SELECT * FROM " + selection.table() + " WHERE " + selection.fid() + " IN (" + ids +
                                ") ORDER BY " + selection.fid();
        argStore.emplace_back("-sql"); argStore.emplace_back(sql);
        argStore.emplace_back("-dialect"); argStore.emplace_back("SQLITE");
        // The result layer keeps the layer's name (and the ids their prefix)
        argStore.emplace_back("-nln"); argStore.emplace_back(layerName);

        CPLStringList argv = cslFromStrings(argStore);
        const GdalOptionsPtr<GDALVectorTranslateOptions> opts(
            GDALVectorTranslateOptionsNew(argv.List(), nullptr));
        if (!opts)
            throw GDALException("Cannot build GDALVectorTranslate options");

        GDALDatasetH srcArr[1] = {layer.dataset()};
        int usageErr = 0;
        auto written = adoptDataset(GDALVectorTranslate(out.c_str(), nullptr, 1, srcArr, opts.get(), &usageErr));
        if (!written || usageErr)
            throw GDALException("Vector translate failed for " + vectorPath);
        // Closed before its bytes are taken: closing writes them
        closeOutputOrThrow(std::move(written), "the result of the query of " + vectorPath);

        vsi_l_offset size = 0;
        const auto buf = stealMemFileBuffer(out.path(), size);
        if (!buf) {
            throw GDALException("Empty vector query result");
        }
        return std::string(reinterpret_cast<char *>(buf.get()), static_cast<size_t>(size));
    }

    int64_t countVectorFeatures(const std::string &vectorPath, const VectorQuery &query)
    {
        if (vectorPath.empty())
            throw InvalidArgsException("countVectorFeatures: vectorPath empty");

        const LayerScope layer(vectorPath, query.layerName);
        return Selection(layer, query, vectorPath).count();
    }

    // ---------------------------------------------------------------------

    std::string describeVector(const std::string &vectorPath,
                               const std::string &layerName)
    {
        if (vectorPath.empty())
            throw InvalidArgsException("describeVector: vectorPath empty");

        const auto dataset = RasterCache::instance().acquireVectorDataset(vectorPath);
        auto *hSrc = GDALDataset::FromHandle(dataset->handle());

        json out;
        const char *drvName = hSrc->GetDriverName();
        out["driver"] = drvName ? drvName : "";

        json layers = json::array();
        if (!layerName.empty()) {
            OGRLayer *l = hSrc->GetLayerByName(layerName.c_str());
            if (!l)
                throw InvalidArgsException("Layer not found: " + layerName);
            layers.push_back(layerToJson(l, true));
        } else {
            const int n = hSrc->GetLayerCount();
            for (int i = 0; i < n; i++) {
                OGRLayer *l = hSrc->GetLayer(i);
                if (l) layers.push_back(layerToJson(l, true));
            }
        }
        out["layers"] = layers;

        return out.dump();
    }

} // namespace ddb
