/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef RASTER_PROTOCOL_H
#define RASTER_PROTOCOL_H

#include <cstddef>
#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "alignment_crop.h"
#include "basicgeometry.h"
#include "exif_protocol.h"
#include "fs.h"
#include "json.h"
#include "cloud_sample.h"
#include "pointcloud_info.h"
#include "thumbs.h"
#include "tile_encoder.h"
#include "video_metadata.h"

namespace ddb
{
    // The messages libddb and the raster helper (gdal-util, apps/gdal-util/PROTOCOL.md) exchange:
    // the lines each side sends and how it understands the lines that come back. No process, no
    // pipe here, and no GDAL: a line is plain data (a path, numbers, a WKT text), so a host
    // rebuilds what the helper found without opening a file.
    namespace raster
    {
        // The version this side implements. A helper is accepted when its major version is the
        // same and its minor version is not lower.
        constexpr int kMajorVersion = 1;
        constexpr int kMinorVersion = 10;

        // The longest line of either side
        constexpr size_t kMaxLineBytes = 16 * 1024 * 1024;

        // How deep the arrays and objects of a line may nest, the outer object included. A line
        // is parsed without recursion, but copying or writing its JSON recurses once per level,
        // on threads whose stacks may be small: a deeper line is refused before anything is done
        // with it (ProtocolError). The protocol needs a few levels.
        constexpr size_t kMaxNestingDepth = 64;

        // The `--version` line ends with "protocol <major>.<minor>", as the line of the other
        // helper programs does
        using Version = exif::protocol::Version;

        std::optional<Version> parseVersionOutput(std::string_view output);
        bool isAccepted(const Version &helper);
        std::string toString(const Version &version);

        // A line that is not what the protocol says (invalid JSON, a member missing or of the
        // wrong type, a base64 text that is none): a broken peer, or a malformed request
        class ProtocolError : public std::runtime_error
        {
          public:
            using std::runtime_error::runtime_error;
        };

        // What a failed request tells about the failure; the host maps each to what it does
        enum class ErrorCode
        {
            Unreadable, // the file cannot be opened or read as what it should be
            Policy,     // the open policy refuses the file
            Limit,      // a resource limit (memory, cpu time, size) was reached
            Crashed,    // the worker ended without an answer
            Timeout,    // the host's deadline passed
            NoSpace,    // no space left on the device the output goes to
            Invalid,    // the operation refuses its arguments for this file (new in 1.3)
            Internal    // anything else: a bad request, an operation that does not exist, a defect
        };

        const char *toString(ErrorCode code);
        std::optional<ErrorCode> parseErrorCode(std::string_view name);

        // The operations (the `op` member of a request)
        namespace op
        {
            constexpr const char *kProbe = "probe";
            constexpr const char *kThumbnail = "thumbnail";
            constexpr const char *kNormalize = "normalize";
            constexpr const char *kGeoproject = "geoproject";
            constexpr const char *kCog = "cog";
            constexpr const char *kCopc = "copc";
            constexpr const char *kVector = "vector";
            // The info of a point cloud (new in 1.2): no params, the result of pointCloudInfoJson
            constexpr const char *kPointCloudInfo = "pointCloudInfo";
            // The sample of a point cloud (new in 1.2), one-shot with progress: params of
            // cloudSampleParamsFromJson, the sample written to `out` (writeCloudSample)
            constexpr const char *kSampleCloud = "sampleCloud";
            // The borders of a raster masked (new in 1.3), one-shot: params of maskParamsFromJson,
            // the masked raster written to `out` (runHelperOperation)
            constexpr const char *kMask = "mask";
            // What GDAL reports of the shape of rasters (new in 1.3), one-shot: params of
            // rasterShapesParamsFromJson, the result of toJson(std::vector<RasterShape>)
            constexpr const char *kRasterShapes = "rasterShapes";
            // Photos resized to JPEGs (new in 1.3), one-shot: params of resizeImagesParamsFromJson,
            // `out` the folder the JPEGs are written in, the result of resizeResultsToJson
            constexpr const char *kResizeImages = "resizeImages";
            // The bands of a multispectral capture merged into one raster (new in 1.3), one-shot:
            // params of mergeBandsParamsFromJson, the raster written to `out`
            constexpr const char *kMergeBands = "mergeBands";
            // The preview of such a merge, a WebP (new in 1.3), one-shot: params of
            // mergePreviewParamsFromJson, the WebP written to `out`
            constexpr const char *kMergePreview = "mergePreview";
            // A raster aligned to a reference (new in 1.3), one-shot: params of alignParamsFromJson,
            // the aligned raster written to `out`, the result of alignResultToJson
            constexpr const char *kAlign = "align";
            // The check of an alignment (new in 1.3), one-shot: params of alignParamsFromJson, no
            // `out`, the result of alignValidationToJson
            constexpr const char *kAlignValidation = "alignValidation";
            // The exact statistics of the bands of a raster (new in 1.5), one-shot: params of
            // statisticsParamsFromJson, no `out`, the result {"bands": statisticsByBandToJson}
            constexpr const char *kStatistics = "statistics";
            // Whether ddb-tilers reads a raster whole (new in 1.6), one-shot: params of
            // validateParamsFromJson, no `out`, the result {"hostReadable": true, "bands":
            // statisticsByBandToJson} or {"hostReadable": false, "reason"}
            constexpr const char *kValidate = "validate";
            // One web map tile of a photo placed on the ground by its footprint (new in 1.6), served
            // by a worker of the pool: params of photoTileParamsFromJson, the tile image written to `out`
            constexpr const char *kPhotoTile = "photoTile";
            // A model (glTF, STL) written as an OBJ (new in 1.7), one-shot: no params, `out` the folder the
            // files are written in, the result of toJson(ConvertedModelFiles)
            constexpr const char *kConvertModel = "convertModel";
            // Where rasters would be on the earth under coordinate systems a user asks for, and the
            // names of coordinate systems their files hold (new in 1.8), one-shot: params of
            // crsProbeParamsFromJson, no `out`, the result of toJson(std::vector<CrsProbeFile>)
            constexpr const char *kCrsProbe = "crsProbe";
            // The coordinate reference system of a GeoTIFF changed in a copy of it (new in 1.8), one-shot:
            // params of setCrsParamsFromJson, `out` the copy (a file in a folder only this request
            // writes to), the result of toJson(SetCrsResult)
            constexpr const char *kSetCrs = "setCrs";
            // The flight track of a video as a GeoJSON file (new in 1.10), one-shot: params of
            // trackParamsFromJson, `out` the file, the result of toJson(TrackResult)
            constexpr const char *kTrack = "track";
        } // namespace op

        // An operation on a user's raster for a call of the host (not a build, not a read): one
        // process with the limits of a build, run by runHelperOperation (helper_operations.h)
        bool isHelperOperation(std::string_view op);
        // Whether `out` of the operation is the folder it writes in (vector, resizeImages, convertModel), not a file
        bool outIsFolder(std::string_view op);

        // A request. `path` is the file to read, `out` the file to write (operations that
        // write). `params` is an object whose members the operation defines.
        struct Request
        {
            int64_t id = 0;
            std::string op;
            fs::path path;
            fs::path out;
            json params = json::object();
        };

        // The files convertModel wrote, by their names in its folder
        struct ConvertedModelFiles
        {
            std::string obj;
            std::string mtl; // empty: none
        };
        json toJson(const ConvertedModelFiles &files);
        // @throws ProtocolError for a result that is not one, or a name that is a path
        ConvertedModelFiles convertedModelFromJson(const json &result);

        // The files an operation for a call reads besides `path` (the rasters of rasterShapes and
        // crsProbe, the photos of resizeImages), which its confinement allows
        // @throws ProtocolError for params that are not the operation's
        std::vector<fs::path> helperOperationInputs(const Request &request);

        // The request line (without the line feed), in ASCII: any other character of a text is a
        // \u escape of JSON, so the line passes unchanged through a command line in any code page.
        // A path that is not valid UTF-8 goes out as base64 in its own member (path64, out64); a
        // relative path as it is: the sender makes paths absolute.
        std::string encodeRequest(const Request &request);

        // @throws ProtocolError for a line that is not a request: not a JSON object, no integer
        // `id`, no string `op`, a malformed `path`/`out` member, `params` that is no object
        Request decodeRequest(std::string_view line);

        // The id of a request line that decodeRequest refuses, when it has one, so the answer
        // names it
        std::optional<int64_t> requestIdOf(std::string_view line);

        // A response. `result` is the operation's, when ok. The error and message otherwise.
        struct Response
        {
            // Empty when the request had none that could be read
            std::optional<int64_t> id;
            bool ok = false;
            json result = json::object();
            ErrorCode error = ErrorCode::Internal;
            std::string message;

            static Response success(std::optional<int64_t> id, json result);
            static Response failure(std::optional<int64_t> id, ErrorCode error, std::string message);
        };

        // The longest message of a failure, in bytes
        constexpr size_t kMaxMessageBytes = 2000;

        // The response line (without the line feed). A message that is not valid UTF-8 has its
        // bad bytes replaced and one that is longer than kMaxMessageBytes is cut.
        std::string encodeResponse(const Response &response);

        // @throws ProtocolError
        Response decodeResponse(std::string_view line);

        // ---- probe

        enum class ProbeKind
        {
            Raster,
            Vector,
            Video // new in 1.9
        };

        const char *toString(ProbeKind kind);

        // The params of a probe. For a video, `sidecar` is its subtitle file (empty: none): the
        // receiver reads no other one, so `sidecarDecided` is always set.
        //
        // For a vector, `source` is the file the user named when `path`
        // is a conversion of it (a DWG converted to a DXF): its sidecars give the coordinate
        // system. `converted` says it is one. Both stay empty for any other file.
        //
        // The .prj next to `source` gives a drawing its coordinate system, unless the sender
        // ignores it (the index re-reads a drawing right after its .prj was removed from the
        // index, while the file is still on disk: cad.h IgnoredSidecarScope). That rule lives in
        // the sender's thread, which the receiver cannot see, so a sender that applies it says
        // what it decided: `sidecarDecided`, and in `sidecar` the .prj that counts (empty: none
        // does). A receiver that is not told reads the .prj it finds.
        struct ProbeParams
        {
            ProbeKind kind = ProbeKind::Raster;
            fs::path source;
            bool converted = false;
            bool sidecarDecided = false;
            fs::path sidecar;
        };

        json toJson(const ProbeParams &params);
        // @throws ProtocolError
        ProbeParams probeParamsFromJson(const json &params);

        // What a probe found of a video (new in 1.9). A value that the file does not state is
        // empty, "" or 0.
        struct VideoProbe
        {
            uint32_t width = 0; // as a player shows it, after the rotation
            uint32_t height = 0;
            std::optional<double> duration;    // s
            std::optional<double> frameRate;   // frames per second
            std::string videoCodec;            // "h264", "hevc", ...
            std::optional<double> captureTime; // ms since the Unix epoch
            std::string make;
            std::string model;
            bool hasCover = false; // the video keeps a picture of itself for a thumbnail

            std::string telemetry;              // the source of the flight data (telemetry_source), "" for none
            std::string protocol;               // the product file of the DJI metadata track
            std::optional<TelemetrySample> fix; // the first position, when there is a source
            size_t damaged = 0;                 // samples of that source that could not be decoded

            // Flight data that is there and cannot be decoded, when no source gives a position
            std::optional<TelemetryError> telemetryError;
            // Not empty: the video, or a source of its flight data, was not read, and why
            std::string notRead;
        };

        // What a probe found, as the entry of the file needs it
        struct ProbeResult
        {
            // "GeoRaster" (a raster with a projection), "Raster" (without), "Vector", "Video" or
            // "GeoVideo" (a video with flight data)
            std::string type;
            // A GeoRaster that needs no conversion into a Cloud Optimized GeoTIFF
            bool isCog = false;
            // The members the entry adds to its properties (width, height, geotransform, bands;
            // vector, georeferenced): empty for a raster without a projection
            json properties = json::object();
            // The projection of a GeoRaster, WKT; empty otherwise. The entry keeps it as its
            // `projection` property.
            std::string wkt;
            BasicPointGeometry pointGeom;
            BasicPolygonGeometry polygonGeom;
            // What the entry shows as its warning when the probe could only describe the file in
            // part (a CAD drawing whose coordinate system GDAL cannot use keeps its properties
            // but has no footprint); empty when the probe is whole. At most kMaxMessageBytes.
            std::string warning;
            // Of a video
            std::optional<VideoProbe> video;
        };

        json toJson(const ProbeResult &result);
        // @throws ProtocolError
        ProbeResult probeResultFromJson(const json &result);

        // ---- track (new in 1.10)

        // The params of a `track`: the flight data of the video `path` from one source, the one the
        // probe named, as a GeoJSON file of at most `maxRateHz` positions per second. `sidecar` is
        // the subtitle file of the source "srt" (empty: none).
        struct TrackParams
        {
            std::string source;
            fs::path sidecar;
            double maxRateHz = kMaxTrackRateHz;
        };

        json toJson(const TrackParams &params);
        // @throws ProtocolError
        TrackParams trackParamsFromJson(const json &params);

        // What a `track` wrote: the positions of the file, those the glitch gate dropped and the
        // samples or captions that could not be decoded
        struct TrackResult
        {
            uint64_t samples = 0;
            uint64_t gateDropped = 0;
            uint64_t damaged = 0;
        };

        json toJson(const TrackResult &result);
        // @throws ProtocolError
        TrackResult trackResultFromJson(const json &result);

        // ---- point cloud info

        // The result of kPointCloudInfo: {"pointCount", "wkt" (when the cloud has a CRS), "dimensions",
        // "bounds" (6 numbers, when known), "pointGeom" and "polygonGeom" (its footprint in EPSG:4326),
        // "warning" (why it has no footprint), "crsStatus" (new in 1.4: toString(PointCloudCrsStatus)),
        // "targetCrs" (new in 1.4, when the COPC of the cloud is built in another CRS:
        // PointCloudCrsPolicy::target)}
        json pointCloudInfoJson(const PointCloudInfo &info);
        // @throws ProtocolError
        PointCloudInfo pointCloudInfoFromJson(const json &result);

        // The params of kSampleCloud: {"shift": [x, y, z], "limit": n}
        json toJson(const CloudSampleParams &params);
        // @throws ProtocolError
        CloudSampleParams cloudSampleParamsFromJson(const json &params);

        // ---- thumbnail

        // The params of a thumbnail: its size in pixels (the longest side) and, for the
        // rendering the visualisation parameters choose (bands, formula, colormap...), those
        // parameters. Without them the thumbnail is the plain one of the file.
        struct ThumbnailParams
        {
            int size = 0;
            std::optional<ThumbVisParams> vis;
            // What the tags of the file say (hasThermalTags, thermal.h): whether a single-band
            // raster of no known sensor renders a formula with its band as the thermal one. The
            // helper reads no tags, so the host reads them and says it here; needsThermalTags
            // says when.
            bool thermalTags = false;
        };

        // Whether the rendering of these params asks whether the file is thermal: a formula whose
        // band filter is detected from the file
        bool needsThermalTags(const ThumbnailParams &params);

        json toJson(const ThumbnailParams &params);
        // @throws ProtocolError
        ThumbnailParams thumbnailParamsFromJson(const json &params);

        // ---- builds

        // Receives the fraction (0 to 1) of a long operation that is done
        using ProgressCallback = std::function<void(double)>;

        // The line a one-shot process writes before its response while it works:
        // {"progress":<fraction>}, the fraction clamped to 0..1 (without the line feed)
        std::string encodeProgress(double fraction);

        // The fraction of a progress line; nullopt for any other line
        std::optional<double> decodeProgress(std::string_view line);

        // The response a line of a one-shot process is: a JSON object with an `ok` member. Any
        // other line (a message of a library, a progress line) is nullopt. The depth of the line is
        // checked before it is parsed, as for every other line of a helper.
        // @throws ProtocolError for a line that nests deeper than kMaxNestingDepth, and for an
        // object with `ok` that is not a valid response
        std::optional<Response> responseOfOutputLine(std::string_view line);

        // The `threads` member of the params of a build (`cog`, `copc`, `vector`): the threads of one
        // build. The host holds the tokens of the CPU pool for them (parallel.h) and says how
        // many it got, since the helper has a pool of its own and could not know. Without it the
        // build takes what the configuration (DDB_BUILD_THREADS) allows.
        // @throws ProtocolError for a member that is not an integer from 1 to 4096
        std::optional<int> buildThreadsFromJson(const json &params);

        // What the host knows of a photo from its EXIF, since the helper reads none: `footprint` is
        // the ground position of the corners of the picture (upper left, lower left, lower right,
        // upper right) as longitude and latitude in EPSG:4326, `width` and `height` its size in
        // pixels. The photo is placed on the ground by these four corners as ground control points.
        struct PhotoGeoreference
        {
            int width = 0;
            int height = 0;
            std::array<std::array<double, 2>, 4> footprint{};
        };

        // The params of a `cog`: the warp and the compression of the COG use `threads`; `photo`
        // places a photo, which has no georeferencing of its own, on the ground; `sourceStatistics`
        // (new in 1.5, absent when false) also writes the exact statistics of the pixels of the
        // input, counted in the same pass, next to `out` (sourceStatsSidecarOf)
        struct CogParams
        {
            std::optional<int> threads;
            std::optional<PhotoGeoreference> photo;
            bool sourceStatistics = false;
        };

        json toJson(const CogParams &params);
        // @throws ProtocolError
        CogParams cogParamsFromJson(const json &params);

        // The params of a `copc`: the point clouds merged with `path` into one, in their order
        // after it (`inputs`), the threads of the build, and the CRS the points are transformed to
        // (`targetCrs`, new in 1.4: "EPSG:<code>", "EPSG:<h>+<v>" or a WKT; absent or empty, the
        // COPC keeps the CRS of its clouds), or none (`dropCrs`, new in 1.4, absent when false: the
        // clouds state a CRS their coordinates do not fit, and the COPC states none; not with
        // targetCrs). The host chooses (PointCloudCrsPolicy), the helper builds with it.
        struct CopcParams
        {
            std::vector<fs::path> inputs;
            std::optional<int> threads;
            std::string targetCrs;
            bool dropCrs = false;
        };

        json toJson(const CopcParams &params);
        // @throws ProtocolError
        CopcParams copcParamsFromJson(const json &params);

        // The result of a `copc` (new in 1.4): what the builder reports of the octree of the COPC
        // it wrote, which the header of the file does not tell. `transformed` whether its points
        // were transformed to the target, `maxNodePoints` the most points of one node (when the
        // builder reports it), `warnings` the builder's warnings ("degenerate octree" for an octree
        // that does not split the cloud). The host reads the rest from the file itself (its CRS,
        // count and bounds).
        struct CopcResult
        {
            bool transformed = false;
            std::optional<uint64_t> maxNodePoints;
            std::vector<std::string> warnings;
        };

        json toJson(const CopcResult &result);
        // @throws ProtocolError
        CopcResult copcResultFromJson(const json &result);

        // The params of a `vector` build. `source` is the file the user named when `path` is a
        // conversion of it (a DWG converted to a DXF by the host): its sidecars give the drawing
        // its coordinate system. Empty for any other file. The thread pool of the MVT writer
        // uses `threads`.
        struct VectorParams
        {
            fs::path source;
            std::optional<int> threads;
        };

        json toJson(const VectorParams &params);
        // @throws ProtocolError
        VectorParams vectorParamsFromJson(const json &params);

        // The params of a `geoproject`: the photo's georeference and `outsize`, the size of the
        // result as gdal_translate -outsize takes it ("100%" or a number of pixels of width; empty:
        // as the picture)
        struct GeoprojectParams : PhotoGeoreference
        {
            std::string outsize;
        };

        json toJson(const GeoprojectParams &params);
        // @throws ProtocolError
        GeoprojectParams geoprojectParamsFromJson(const json &params);

        // The params of a `photoTile` (new in 1.6): the photo's georeference, the tile `z`/`x`/`y` (z from 0
        // to 30, x and y within the 2^z tiles of the zoom), `y` a TMS row (counted from the south) when
        // `tms`, else an XYZ row (from the north), the side of the tile in pixels (`tileSize`, a power of
        // two from 1 to 4096) and the encoding of the image (`format`: "png", "jpg" or "webp")
        struct PhotoTileParams : PhotoGeoreference
        {
            int z = 0;
            int x = 0;
            int y = 0;
            bool tms = false;
            int tileSize = 256;
            ImageFormat format = ImageFormat::Png;
        };

        json toJson(const PhotoTileParams &params);
        // @throws ProtocolError
        PhotoTileParams photoTileParamsFromJson(const json &params);

        // The params of a `mask` (gdal_nearblack -setmask -alg floodfill): how far from black (or
        // white, or `color`) a border pixel may be (`nearDist`, -near), white borders (`white`),
        // or borders of a colour (`color`: "c1,c2,c3...", -color), and the threads of the build
        struct MaskParams
        {
            int nearDist = 15;
            bool white = false;
            std::string color;
            std::optional<int> threads;
        };

        json toJson(const MaskParams &params);
        // @throws ProtocolError
        MaskParams maskParamsFromJson(const json &params);

        // The params of a `statistics` (new in 1.5): the NoData value that replaces the one of
        // each band (`nodata`, a finite number; absent: the bands' own) and the threads of the pass
        struct StatisticsParams
        {
            std::optional<double> nodata;
            std::optional<int> threads;
        };

        json toJson(const StatisticsParams &params);
        // @throws ProtocolError
        StatisticsParams statisticsParamsFromJson(const json &params);

        // The params of a `validate` (new in 1.6): the threads of the pass
        struct ValidateParams
        {
            std::optional<int> threads;
        };

        json toJson(const ValidateParams &params);
        // @throws ProtocolError
        ValidateParams validateParamsFromJson(const json &params);

        // The params of a `rasterShapes`: the rasters (`inputs`, a path each as the inputs of a copc),
        // and whether their xml:XMP is asked for too (`xmp`)
        struct RasterShapesParams
        {
            std::vector<fs::path> inputs;
            bool xmp = false;
        };

        json toJson(const RasterShapesParams &params);
        // @throws ProtocolError
        RasterShapesParams rasterShapesParamsFromJson(const json &params);

        // What GDAL reports of the shape of a raster, or why it cannot be read
        struct RasterShape
        {
            int width = 0;
            int height = 0;
            int bands = 0;
            std::string type;                                  // GDAL's name of the type of band 1
            std::optional<std::array<double, 6>> geoTransform; // none without one
            std::string wkt;                                   // GDALGetProjectionRef ("" without a CRS)
            std::vector<std::string> descriptions;             // GDALGetDescription of each band
            std::string xmp;                                   // the xml:XMP of the raster, when asked for
            std::string error;                                 // not empty: the raster cannot be read
        };

        // {"shapes": [{"width", "height", "bands", "type", "geoTransform"?, "wkt", "descriptions", "xmp"?} or {"error"},
        // ...]}, in
        // the order of the inputs
        json toJson(const std::vector<RasterShape> &shapes);
        // @throws ProtocolError for a result that is not that, or that has not `count` shapes
        std::vector<RasterShape> rasterShapesFromJson(const json &result, size_t count);

        // How the pixels of a raster are placed in a coordinate reference system
        enum class Georeference
        {
            None,         // neither a geotransform nor ground control points
            GeoTransform, // a geotransform, from the file or from a world file next to it
            Gcps          // ground control points
        };

        // "none", "geotransform", "gcps"
        const char *toString(Georeference georeference);

        // The params of a `crsProbe` (new in 1.8): the rasters (`inputs`), the coordinate reference
        // systems each is placed in (`crs`, WKT 2 texts), and whether the names of coordinate systems in
        // the bytes of each file (`traces`) and the coordinate systems that files next to it state
        // (`companions`) are returned too. With `candidates` each file whose own coordinate system puts
        // it nowhere on the earth also gets the coordinate systems its traces and companions name, read
        // and placed by the helper (CrsCandidate).
        struct CrsProbeParams
        {
            std::vector<fs::path> inputs;
            std::vector<std::string> crs;
            bool traces = false;
            bool companions = false;
            bool candidates = false;
        };

        json toJson(const CrsProbeParams &params);
        // @throws ProtocolError
        CrsProbeParams crsProbeParamsFromJson(const json &params);

        // Where a raster is under one coordinate reference system: placeable when its corners and its
        // center are finite longitudes and latitudes of WGS 84 (latitude within [-90, 90]); then the
        // closed ring of the footprint and the center, as [longitude, latitude]
        struct CrsPlacement
        {
            bool placeable = false;
            std::vector<std::array<double, 2>> footprint;
            std::array<double, 2> center{};
        };

        // A file next to a raster (its leaf name) and the coordinate system text it holds
        struct CrsCompanion
        {
            std::string file;
            std::string text;
        };

        // A coordinate system a file points to without stating it as its own: the projected CRS that a name
        // in its bytes is the name of, or the one of a file next to it. Only its horizontal part is kept (a
        // vertical part tells nothing of another file), as WKT 2 (2019), with where the raster would be under it.
        struct CrsCandidate
        {
            // where it comes from: kCandidateFileTrace or kCandidateCompanion
            std::string source;
            // the name in the bytes of the file (a file trace), or the name of the file next to it (a companion)
            std::string evidence;
            std::string wkt;
            CrsPlacement at;
        };
        constexpr const char *kCandidateFileTrace = "file-trace";
        constexpr const char *kCandidateCompanion = "companion";

        // What crsProbe found of a raster, or why it cannot be read
        struct CrsProbeFile
        {
            std::string wkt; // the CRS the file states ("" without one)
            Georeference georef = Georeference::None;
            // GDAL reports the layout of the file as COG (IMAGE_STRUCTURE LAYOUT=COG): the files it
            // refuses to update unless the caller accepts that the layout is lost
            bool cogLayout = false;
            std::vector<CrsPlacement> at; // one per requested CRS
            std::vector<std::string> traces;
            std::vector<CrsCompanion> companions;
            // Only when asked for, and only for a raster with a georeference whose own CRS is none, a local
            // one or another that puts it nowhere on the earth
            std::vector<CrsCandidate> candidates;
            std::string error; // not empty: the raster cannot be read; nothing else is set
        };

        // {"files": [{"wkt", "georef", "cogLayout", "at": [{"placeable", "footprint", "center"}], "traces"?,
        // "companions"? [{"file", "text"}], "candidates"? [{"source", "evidence", "wkt", "at"}]} or {"error"},
        // ...]}, in the order of the inputs
        // The traces, the companions and the candidates are written when `params` asked for them
        json toJson(const std::vector<CrsProbeFile> &files, const CrsProbeParams &params);
        // @throws ProtocolError for a result that is not that, that has not `count` files, or whose files
        // have not `crsCount` placements (a file with an error has none)
        std::vector<CrsProbeFile> crsProbeFromJson(const json &result, size_t count, size_t crsCount);

        // The params of a `setCrs` (new in 1.8): the coordinate reference system the GeoTIFF gets (`crs`, a
        // WKT 2 text)
        struct SetCrsParams
        {
            std::string crs;
        };

        json toJson(const SetCrsParams &params);
        // @throws ProtocolError
        SetCrsParams setCrsParamsFromJson(const json &params);

        // What a `setCrs` did: `changed` is false when the file has the CRS already (the same CRS, the
        // vertical part included) and nothing was written; else `out` is the file with the new CRS.
        // `previous` is the CRS the file stated (the one of its ground control points for a file
        // georeferenced by them) and `current` the one read back from `out` (the unchanged file's when
        // nothing was written), as the WKT GDAL reports; "" for none.
        struct SetCrsResult
        {
            bool changed = false;
            std::string previous;
            std::string current;
        };

        json toJson(const SetCrsResult &result);
        // @throws ProtocolError for a result that is not that
        SetCrsResult setCrsResultFromJson(const json &result);

        // The params of a `resizeImages`: each photo (`source`, a path) written as a JPEG of quality
        // `quality` and of size `width` x `height` (average resampling, the EXIF left out; 16-bit
        // samples scaled from the range of their type) to `name`, a file name in the folder `out`
        struct ResizeImagesParams
        {
            struct Image
            {
                fs::path source;
                std::string name;
                int width = 0;
                int height = 0;
            };
            std::vector<Image> images;
            int quality = 95;
            std::optional<int> threads;
        };

        json toJson(const ResizeImagesParams &params);
        // @throws ProtocolError (a name that is not a plain file name among them)
        ResizeImagesParams resizeImagesParamsFromJson(const json &params);

        // {"errors": ["" for a photo written, else why it was not]}, in the order of the images
        json resizeResultsToJson(const std::vector<std::string> &errors);

        // The params of a `mergeBands`: the files of the bands (`inputs`), stacked in their order
        // (gdalbuildvrt -separate -r average) and written as a tiled GeoTIFF (gdalwarp -multi for
        // georeferenced bands, else gdal_translate; JPEG quality 90 for 3 or 4 bands of 8 bits, else
        // LZW with the predictor of the type), each band shifted into place first when `crop` is given;
        // `names` the description of each band of the result, `xmp` its xml:XMP ("" for none)
        struct MergeBandsParams
        {
            std::vector<fs::path> inputs;
            std::optional<AlignmentCrop> crop;
            std::vector<std::string> names;
            std::string xmp;
            std::optional<int> threads;
        };

        json toJson(const MergeBandsParams &params);
        // @throws ProtocolError
        MergeBandsParams mergeBandsParamsFromJson(const json &params);

        // The params of a `mergePreview`: the stack of `inputs`, its `bands` (1-based, at least 3)
        // scaled to bytes and written as a WebP of `size` x `size` pixels
        struct MergePreviewParams
        {
            std::vector<fs::path> inputs;
            std::vector<int> bands;
            int size = 0;
        };

        // The params of an `align` and an `alignValidation`: the raster `path` is aligned to (`reference`)
        // and the options of the alignment (align.h, as the host and the helper of one build write them)
        struct AlignParams
        {
            fs::path reference;
            json options = json::object();
        };

        json toJson(const AlignParams &params);
        // @throws ProtocolError
        AlignParams alignParamsFromJson(const json &params);

        json toJson(const MergePreviewParams &params);
        // @throws ProtocolError
        MergePreviewParams mergePreviewParamsFromJson(const json &params);
        // @throws ProtocolError for a result that is not that, or that has not `count` items
        std::vector<std::string> resizeResultsFromJson(const json &result, size_t count);

    } // namespace raster
} // namespace ddb

#endif // RASTER_PROTOCOL_H
