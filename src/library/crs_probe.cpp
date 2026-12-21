/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// The crsProbe operation of the raster helper (crs_probe.h): where rasters would be on the earth
// under coordinate systems a user asks for, without reading a pixel or changing a file.

#include "crs_probe.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <set>
#include <string_view>
#include <system_error>

#include "cancellation.h"
#include "crs_names.h"
#include "crs_support.h"
#include "cpl_minixml.h"
#include "exceptions.h"
#include "gdal_open_policy.h"
#include "gdal_raii.h"
#include "mio.h"
#include "raster_footprint.h"
#include "raster_ops.h"

namespace ddb::raster
{
    namespace
    {
        // The first `limit` bytes of the file; nothing when it cannot be read
        std::string readHead(const fs::path &file, size_t limit)
        {
            std::ifstream in(file, std::ios::binary);
            if (!in)
                return {};
            std::string bytes(limit, '\0');
            in.read(bytes.data(), static_cast<std::streamsize>(limit));
            bytes.resize(static_cast<size_t>(in.gcount()));
            return bytes;
        }

        std::string trimmed(const std::string &text)
        {
            const auto isBlank = [](unsigned char c) { return c == ' ' || (c >= '\t' && c <= '\r') || c == '\0'; };
            size_t first = 0, last = text.size();
            while (first < last && isBlank(static_cast<unsigned char>(text[first])))
                first++;
            while (last > first && isBlank(static_cast<unsigned char>(text[last - 1])))
                last--;
            return text.substr(first, last - first);
        }

        // The text of a file next to a raster when it is there, is a regular file and is not too long
        std::optional<std::string> companionText(const fs::path &file)
        {
            std::error_code error;
            if (!fs::is_regular_file(file, error) || error)
                return std::nullopt;
            const auto size = fs::file_size(file, error);
            if (error || size > kMaxCompanionBytes)
                return std::nullopt;
            return readHead(file, kMaxCompanionBytes);
        }

        // The SRS element of a PAM file (`<name>.aux.xml`), which GDAL does not read here
        std::string srsOfPam(const std::string &xml)
        {
            if (xml.empty())
                return {};
            const std::unique_ptr<CPLXMLNode, decltype(&CPLDestroyXMLNode)> tree(CPLParseXMLString(xml.c_str()),
                                                                                  &CPLDestroyXMLNode);
            if (!tree)
                return {};
            const CPLXMLNode *srs = CPLSearchXMLNode(tree.get(), "SRS");
            const char *text = srs != nullptr ? CPLGetXMLValue(srs, nullptr, nullptr) : nullptr;
            return text != nullptr ? trimmed(text) : std::string();
        }

        // Whether GDAL reports the layout of the dataset as the one of a Cloud Optimized GeoTIFF
        bool hasCogLayout(GDALDatasetH dataset)
        {
            const char *layout = GDALGetMetadataItem(dataset, "LAYOUT", "IMAGE_STRUCTURE");
            return layout != nullptr && std::string_view(layout) == "COG";
        }

        // The coordinate systems the names in the bytes of a file and the files next to it state, and where
        // the raster would be under each: the horizontal part, as WKT 2, once for each source and text
        std::vector<CrsCandidate> candidatesOf(const PixelPlacement &placement, const std::vector<std::string> &traces,
                                               const std::vector<CrsCompanion> &companions, const fs::path &path)
        {
            std::vector<CrsCandidate> candidates;
            const auto add = [&](const char *source, const std::string &evidence, const OGRSpatialReference &srs) {
                std::string wkt;
                try
                {
                    wkt = crsutil::toWkt2(horizontalSrs(srs));
                }
                catch (const GDALException &)
                {
                    return;
                }
                const bool repeated = std::any_of(candidates.begin(), candidates.end(), [&](const CrsCandidate &known) {
                    return known.source == source && known.evidence == evidence && known.wkt == wkt;
                });
                if (!repeated)
                    candidates.push_back({source, evidence, wkt, placeUnder(placement, wkt, path)});
            };

            for (const std::string &trace : traces)
            {
                const auto named = crsutil::projectedCrsIn(trace);
                OGRSpatialReference srs;
                if (named && setSrsFromUserInput(srs, named->definition.c_str()) == OGRERR_NONE)
                    add(kCandidateFileTrace, named->name, srs);
            }
            for (const CrsCompanion &companion : companions)
            {
                OGRSpatialReference srs;
                if (crsutil::readUserCrs(companion.text, srs) == crsutil::CrsRefusal::None)
                    add(kCandidateCompanion, companion.file, srs);
            }
            return candidates;
        }

        CrsProbeFile probeFile(const fs::path &path, const CrsProbeParams &params)
        {
            const ScopedThreadConfigOption vertical = reportVerticalCrs();
            CrsProbeFile file;
            const std::string utf8 = io::toUtf8(path);
            std::optional<PixelPlacement> placement;
            {
                const auto dataset = openUserRaster(utf8);
                if (!dataset)
                {
                    file.error = "The file cannot be opened as a raster.";
                    return file;
                }
                GDALDatasetH handle = datasetHandle(dataset);
                file.cogLayout = hasCogLayout(handle);

                try
                {
                    placement = placementOf(handle, path);
                }
                catch (const GDALException &)
                {
                    // Ground control points that GDAL cannot build a transform of place nothing
                    file.georef = Georeference::Gcps;
                    file.wkt = gcpProjection(handle);
                }
                if (placement)
                {
                    file.georef = placement->kind;
                    file.wkt = placement->wkt;
                }
                for (const std::string &wkt : params.crs)
                    file.at.push_back(placement ? placeUnder(*placement, wkt, path) : CrsPlacement());

                // The candidates are for a raster that can be placed and whose own CRS is no help
                const bool wantsCandidates = params.candidates && placement && placement->kind != Georeference::None &&
                                             !crsutil::isUsableWkt(file.wkt);
                if (params.traces || wantsCandidates)
                    file.traces = traceNamesIn(readHead(path, kMaxTraceBytes));
                if (params.companions || wantsCandidates)
                    file.companions = companionsOf(path);
                if (wantsCandidates)
                    file.candidates = candidatesOf(*placement, file.traces, file.companions, path);
                if (!params.traces)
                    file.traces.clear();
                if (!params.companions)
                    file.companions.clear();
            }
            return file;
        }
    } // namespace

    ScopedThreadConfigOption reportVerticalCrs()
    {
        return ScopedThreadConfigOption("GTIFF_REPORT_COMPD_CS", "YES");
    }

    CrsPlacement placeUnder(const PixelPlacement &placement, const std::string &wkt, const fs::path &path)
    {
        CrsPlacement result;
        if (placement.kind == Georeference::None)
            return result;

        ProbeResult footprint;
        try
        {
            addFootprint(footprint, wkt, placement.pixels, path);
        }
        catch (const GDALException &)
        {
            // A corner that does not transform: the raster is not on the earth under this CRS
            return result;
        }
        const auto &ring = footprint.polygonGeom.points;
        const auto &center = footprint.pointGeom.points;
        if (ring.size() != 5 || center.size() != 1)
            return result;

        const auto onEarth = [](const Point &p) {
            return std::isfinite(p.x) && std::isfinite(p.y) && p.y >= -90.0 && p.y <= 90.0;
        };
        if (!std::all_of(ring.begin(), ring.end(), onEarth) || !onEarth(center.front()))
            return result;

        result.placeable = true;
        for (const Point &p : ring)
            result.footprint.push_back({p.x, p.y});
        result.center = {center.front().x, center.front().y};
        return result;
    }

    std::vector<std::string> traceNamesIn(const std::string &bytes)
    {
        std::vector<std::string> names;
        std::set<std::string> seen;
        const auto take = [&](const std::string &part) {
            const std::string name = trimmed(part);
            if (name.size() >= kMinTraceLength && name.size() <= kMaxTraceLength && names.size() < kMaxTraces && seen.insert(name).second)
                names.push_back(name);
        };

        // A run of printable ASCII, split at '|': every part but the last is followed by one
        std::string part;
        for (const char c : bytes)
        {
            const auto byte = static_cast<unsigned char>(c);
            if (byte < 0x20 || byte > 0x7E)
                part.clear(); // the run ends: the part it ends with is followed by no '|'
            else if (c == '|')
            {
                take(part);
                part.clear();
            }
            else
                part += c;
        }
        return names;
    }

    std::vector<CrsCompanion> companionsOf(const fs::path &raster)
    {
        std::vector<CrsCompanion> companions;
        fs::path prj = raster;
        prj.replace_extension(".prj");
        if (const auto text = companionText(prj))
            if (const std::string crs = trimmed(*text); !crs.empty())
                companions.push_back({io::toUtf8(prj.filename()), crs});

        const fs::path aux = io::concat(raster, ".aux.xml");
        if (const auto xml = companionText(aux))
            if (const std::string crs = srsOfPam(*xml); !crs.empty())
                companions.push_back({io::toUtf8(aux.filename()), crs});
        return companions;
    }

    std::vector<CrsProbeFile> probeRasterCrs(const CrsProbeParams &params)
    {
        for (const std::string &wkt : params.crs)
            if (!srsFromWkt(wkt.c_str()))
                throw InvalidArgsException("A coordinate system to place the rasters in cannot be read");

        std::vector<CrsProbeFile> files;
        for (const fs::path &path : params.inputs)
        {
            cancel::throwIfCanceled();
            try
            {
                files.push_back(probeFile(path, params));
            }
            catch (const CanceledException &)
            {
                throw;
            }
            catch (const GDALException &)
            {
                // What GDAL says may name the file: the file's reader gets a sentence of ours
                CrsProbeFile failed;
                failed.error = "The file cannot be read as a raster.";
                files.push_back(std::move(failed));
            }
        }
        return files;
    }
} // namespace ddb::raster
