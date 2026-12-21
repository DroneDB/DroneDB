/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// The suggestions of a coordinate system for rasters that have none (DDBSuggestRasterCrs): what the file
// itself still holds of one, what files next to it state, and what the rasters near it in the same dataset use.

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <unordered_map>

#include "cancellation.h"
#include "crs_support.h"
#include "database.h"
#include "dbops.h"
#include "exceptions.h"
#include "gdal_raii.h"
#include "mathutil.h"
#include "raster_crs.h"
#include "raster_helper.h"

namespace ddb::raster
{
    namespace
    {
        // The most coordinate systems the rasters are placed in for one request: the ones the most rasters
        // of the dataset use (a dataset has a few; each costs a transform for each file)
        constexpr size_t kMaxGroups = 64;

        // A raster of the index that has a CRS, with its center
        struct Neighbour
        {
            std::string path;
            double lon = 0.0, lat = 0.0;
        };

        // The rasters of the dataset that have the same horizontal CRS
        struct Group
        {
            OGRSpatialReference horizontal;
            std::string wkt2;
            std::vector<Neighbour> members;
        };

        // The center the index gives a raster: its point, or else the middle of its footprint
        std::optional<std::array<double, 2>> centerOf(const Entry &entry)
        {
            if (!entry.point_geom.points.empty())
                return std::array<double, 2>{entry.point_geom.points.front().x, entry.point_geom.points.front().y};
            // The ring is closed: its last point is its first
            const auto &ring = entry.polygon_geom.points;
            if (ring.size() < 2)
                return std::nullopt;
            double lon = 0.0, lat = 0.0;
            for (size_t i = 0; i + 1 < ring.size(); i++)
            {
                lon += ring[i].x;
                lat += ring[i].y;
            }
            const double count = static_cast<double>(ring.size() - 1);
            return std::array<double, 2>{lon / count, lat / count};
        }

        // The georeferenced rasters of the index whose CRS puts them on the earth, grouped by their horizontal CRS
        std::vector<Group> groupsOf(const std::vector<Entry> &entries)
        {
            std::vector<Group> groups;
            // The groups the CRS texts of the index belong to (-1: not usable): a dataset repeats a few texts
            std::unordered_map<std::string, int> groupOfText;

            const auto groupFor = [&](const std::string &text) -> int {
                if (const auto known = groupOfText.find(text); known != groupOfText.end())
                    return known->second;
                int found = -1;
                OGRSpatialReference srs;
                if (srs.importFromWkt(text.c_str()) == OGRERR_NONE && crsutil::isUsable(crsutil::kindOf(srs)))
                {
                    try
                    {
                        OGRSpatialReference horizontal = horizontalSrs(srs);
                        for (size_t i = 0; i < groups.size() && found < 0; i++)
                            if (crsutil::isSame(horizontal, groups[i].horizontal))
                                found = static_cast<int>(i);
                        if (found < 0)
                        {
                            std::string wkt2 = crsutil::toWkt2(horizontal);
                            groups.push_back({std::move(horizontal), std::move(wkt2), {}});
                            found = static_cast<int>(groups.size()) - 1;
                        }
                    }
                    catch (const GDALException &)
                    {
                        found = -1;
                    }
                }
                groupOfText.emplace(text, found);
                return found;
            };

            for (const Entry &entry : entries)
            {
                if (entry.type != EntryType::GeoRaster)
                    continue;
                const auto projection = entry.properties.find("projection");
                if (projection == entry.properties.end() || !projection->is_string() || projection->get_ref<const std::string &>().empty())
                    continue;
                const auto center = centerOf(entry);
                if (!center)
                    continue;
                if (const int group = groupFor(projection->get<std::string>()); group >= 0)
                    groups[static_cast<size_t>(group)].members.push_back({entry.path, (*center)[0], (*center)[1]});
            }

            if (groups.size() > kMaxGroups)
            {
                std::stable_sort(groups.begin(), groups.end(),
                                 [](const Group &a, const Group &b) { return a.members.size() > b.members.size(); });
                groups.resize(kMaxGroups);
            }
            return groups;
        }

        // The sources of evidence in the order of a suggestion: the stronger first
        enum class Source
        {
            Companion,
            FileTrace,
            Dataset
        };

        const char *toString(Source source)
        {
            switch (source)
            {
            case Source::Companion:
                return kCandidateCompanion;
            case Source::FileTrace:
                return kCandidateFileTrace;
            case Source::Dataset:
                break;
            }
            return "dataset";
        }

        struct Evidence
        {
            Source source = Source::Dataset;
            std::string text;       // a file trace: the name; a companion: the path of its file
            size_t files = 0;       // dataset: the rasters of the group, the file itself not counted
            double km = 0.0;        // dataset: the distance to the nearest
            std::string nearestPath;
        };

        json evidenceJson(const Evidence &evidence)
        {
            switch (evidence.source)
            {
            case Source::Companion:
                return {{"source", toString(evidence.source)}, {"path", evidence.text}};
            case Source::FileTrace:
                return {{"source", toString(evidence.source)}, {"text", evidence.text}};
            case Source::Dataset:
                break;
            }
            return {{"source", toString(evidence.source)},
                    {"files", evidence.files},
                    {"nearestKm", std::round(evidence.km * 100.0) / 100.0},
                    {"nearestPath", evidence.nearestPath}};
        }

        // A horizontal CRS and why it may be the one of a file
        struct Suggestion
        {
            OGRSpatialReference horizontal;
            std::string wkt2;
            CrsInfo info;
            std::vector<Evidence> evidence;

            bool has(Source source) const
            {
                return std::any_of(evidence.begin(), evidence.end(), [&](const Evidence &e) { return e.source == source; });
            }

            size_t sources() const
            {
                size_t count = 0;
                for (const Source source : {Source::Companion, Source::FileTrace, Source::Dataset})
                    count += has(source) ? 1 : 0;
                return count;
            }

            double nearestKm() const
            {
                double km = std::numeric_limits<double>::infinity();
                for (const Evidence &e : evidence)
                    if (e.source == Source::Dataset)
                        km = std::min(km, e.km);
                return km;
            }

            json toJson() const
            {
                json items = json::array();
                for (const Evidence &e : evidence)
                    items.push_back(evidenceJson(e));
                return {{"crs", info.epsg ? "EPSG:" + std::to_string(*info.epsg) : wkt2},
                        {"name", info.name ? json(*info.name) : json(nullptr)},
                        {"epsg", info.epsg ? json(*info.epsg) : json(nullptr)},
                        {"evidence", std::move(items)}};
            }
        };

        // The suggestions of one file: the same horizontal CRS from several sources is one
        class Suggestions
        {
          public:
            // Whether the center of the file is where the CRS is used (a CRS without an area of use: it is)
            static bool usedAt(const OGRSpatialReference &horizontal, const std::array<double, 2> &center)
            {
                const auto area = crsutil::areaOfUse(horizontal);
                return !area || crsutil::contains(*area, center[0], center[1], 0.0);
            }

            void add(OGRSpatialReference horizontal, std::string wkt2, Evidence evidence)
            {
                CrsInfo info = describeCrs(horizontal);
                for (Suggestion &known : items_)
                    if (crsutil::isSame(horizontal, known.horizontal))
                    {
                        // The CRS under the name of an EPSG code is better to give than the same CRS without one
                        if (!known.info.epsg && info.epsg)
                        {
                            known.horizontal = std::move(horizontal);
                            known.wkt2 = std::move(wkt2);
                            known.info = std::move(info);
                        }
                        known.evidence.push_back(std::move(evidence));
                        return;
                    }
                items_.push_back({std::move(horizontal), std::move(wkt2), std::move(info), {std::move(evidence)}});
            }

            // The most sources first; for as many, the companion, the file trace, the dataset, then the nearer
            json ordered()
            {
                for (Suggestion &item : items_)
                    std::stable_sort(item.evidence.begin(), item.evidence.end(),
                                     [](const Evidence &a, const Evidence &b) { return a.source < b.source; });
                std::stable_sort(items_.begin(), items_.end(), [](const Suggestion &a, const Suggestion &b) {
                    if (a.sources() != b.sources())
                        return a.sources() > b.sources();
                    for (const Source source : {Source::Companion, Source::FileTrace, Source::Dataset})
                        if (a.has(source) != b.has(source))
                            return a.has(source);
                    return a.nearestKm() < b.nearestKm();
                });
                json list = json::array();
                for (const Suggestion &item : items_)
                    list.push_back(item.toJson());
                return list;
            }

          private:
            std::vector<Suggestion> items_;
        };

        // The dataset path of a file next to the entry at `path`
        std::string pathBeside(const std::string &path, const std::string &name)
        {
            const auto slash = path.rfind('/');
            return slash == std::string::npos ? name : path.substr(0, slash + 1) + name;
        }

        // The suggestions of a file, from what the helper found of it and the groups it was placed in
        json suggestionsOf(const PreviewFile &file, const CrsProbeFile &probed, const std::vector<Group> &groups)
        {
            Suggestions suggestions;
            // A file that cannot be read has no evidence, and a file with a CRS of use needs none
            if (!probed.error.empty() || crsutil::isUsableWkt(probed.wkt))
                return json::array();

            for (const CrsCandidate &candidate : probed.candidates)
            {
                OGRSpatialReference srs;
                if (!candidate.at.placeable || srs.importFromWkt(candidate.wkt.c_str()) != OGRERR_NONE ||
                    !Suggestions::usedAt(srs, candidate.at.center))
                    continue;
                const bool companion = candidate.source == kCandidateCompanion;
                Evidence evidence;
                evidence.source = companion ? Source::Companion : Source::FileTrace;
                evidence.text = companion ? pathBeside(file.path, candidate.evidence) : candidate.evidence;
                suggestions.add(std::move(srs), candidate.wkt, std::move(evidence));
            }

            for (size_t i = 0; i < groups.size() && i < probed.at.size(); i++)
            {
                const CrsPlacement &placement = probed.at[i];
                if (!placement.placeable || !Suggestions::usedAt(groups[i].horizontal, placement.center))
                    continue;
                Evidence evidence;
                evidence.km = std::numeric_limits<double>::infinity();
                for (const Neighbour &member : groups[i].members)
                {
                    if (member.path == file.path)
                        continue;
                    evidence.files++;
                    const double km = haversineMeters(placement.center[0], placement.center[1], member.lon, member.lat) / 1000.0;
                    if (km < evidence.km)
                    {
                        evidence.km = km;
                        evidence.nearestPath = member.path;
                    }
                }
                if (evidence.files == 0 || evidence.km > kMaxNeighbourKm)
                    continue;
                suggestions.add(groups[i].horizontal, groups[i].wkt2, std::move(evidence));
            }
            return suggestions.ordered();
        }
    } // namespace

    json suggestRasterCrs(Database *db, const std::vector<std::string> &paths)
    {
        if (paths.empty())
            throw InvalidArgsException("No rasters provided");
        if (paths.size() > kMaxRasterCrsPaths)
            throw InvalidArgsException("At most " + std::to_string(kMaxRasterCrsPaths) + " rasters at once");

        cancel::throwIfCanceled();
        // The one read of the index: the rasters asked for and the georeferenced ones around them
        EntryQuery query;
        query.types = rasterCrsEntryTypes();
        const std::vector<Entry> entries = listEntries(db, query);
        const std::vector<PreviewFile> files = rasterCrsFilesIn(db, entries, paths);
        const std::vector<Group> groups = groupsOf(entries);

        std::vector<fs::path> rasters;
        for (const PreviewFile &file : files)
            rasters.push_back(file.file);
        std::vector<std::string> crs;
        for (const Group &group : groups)
            crs.push_back(group.wkt2);
        // The one run of the helper: it reads the files asked for and no other
        const std::vector<CrsProbeFile> probed = crsProbeOf(rasters, crs, false, false, true);

        json items = json::array();
        for (size_t i = 0; i < files.size(); i++)
            items.push_back({{"path", files[i].path}, {"suggestions", suggestionsOf(files[i], probed[i], groups)}});
        return {{"files", std::move(items)}};
    }
} // namespace ddb::raster
