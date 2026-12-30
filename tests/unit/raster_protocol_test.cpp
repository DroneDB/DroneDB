/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// The messages of libddb and the raster helper (apps/gdal-util/PROTOCOL.md): the request and
// response lines, file names that are not UTF-8, lines that are not what the protocol says, the
// version line, and the params and results of the probe and thumbnail operations. Canned lines,
// no process and no file.

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "../../vendor/base64/base64.h"
#include "gtest/gtest.h"
#include "json.h"
#include "mio.h"
#include "raster_protocol.h"

namespace
{
    using namespace ddb;
    using raster::ErrorCode;
    using raster::ProtocolError;
    using raster::Request;
    using raster::Response;

    // Whether decoding the line as a request fails
    bool refusedRequest(const std::string &line)
    {
        try
        {
            raster::decodeRequest(line);
            return false;
        }
        catch (const ProtocolError &)
        {
            return true;
        }
    }

    bool refusedResponse(const std::string &line)
    {
        try
        {
            raster::decodeResponse(line);
            return false;
        }
        catch (const ProtocolError &)
        {
            return true;
        }
    }

    json plainThumbnailParams()
    {
        return raster::toJson(raster::ThumbnailParams{256, std::nullopt});
    }

    // ------------------------------------------------------------------ requests

    TEST(RasterProtocol, aRequestSurvivesEncodingAndDecoding)
    {
        Request request;
        request.id = 9007199254740993; // beyond what a double holds
        request.op = raster::op::kThumbnail;
        request.path = io::fromUtf8("/data/ds/orthophoto \xC3\xA8.tif");
        request.out = io::fromUtf8("/tmp/ddb/out/thumb.webp");
        request.params = plainThumbnailParams();

        const std::string line = raster::encodeRequest(request);
        EXPECT_EQ(line.find('\n'), std::string::npos);
        EXPECT_EQ(line.find("path64"), std::string::npos);

        const Request back = raster::decodeRequest(line);
        EXPECT_EQ(back.id, request.id);
        EXPECT_EQ(back.op, request.op);
        EXPECT_EQ(back.path, request.path);
        EXPECT_EQ(back.out, request.out);
        EXPECT_EQ(back.params, request.params);
    }

    // A build sends its request on the command line, which Windows passes to the program in its
    // ANSI code page: a request is ASCII, whatever the paths and params, and decodes to the text
    TEST(RasterProtocol, aRequestIsAsciiAndKeepsItsText)
    {
        Request request;
        request.id = 3;
        request.op = raster::op::kCog;
        request.path = io::fromUtf8("/data/ddb_citt\xC3\xA0_\xC3\xBC/ortho_\xC3\xA9.tif");
        request.out = io::fromUtf8("/tmp/ddb/\xE6\x97\xA5\xE6\x9C\xAC/\xF0\x9F\x8C\x8D.tif");
        request.params = json{{"name", "Z\xC3\xBCrich"}};

        const std::string line = raster::encodeRequest(request);
        EXPECT_TRUE(std::all_of(line.begin(), line.end(), [](char c) { return static_cast<unsigned char>(c) < 0x80; }))
            << line;
        EXPECT_NE(line.find("\\u00e0"), std::string::npos) << line;

        const Request back = raster::decodeRequest(line);
        EXPECT_EQ(back.path, request.path);
        EXPECT_EQ(back.out, request.out);
        EXPECT_EQ(back.params, request.params);
    }

    TEST(RasterProtocol, aRequestWithoutOutputHasNoOutMember)
    {
        Request request;
        request.id = 1;
        request.op = raster::op::kProbe;
        request.path = io::fromUtf8("/data/a.tif");
        EXPECT_EQ(json::parse(raster::encodeRequest(request)).count("out"), 0u);
        EXPECT_TRUE(raster::decodeRequest(raster::encodeRequest(request)).out.empty());
    }

#ifndef _WIN32
    TEST(RasterProtocol, aPathThatIsNotUtf8TravelsAsBase64)
    {
        Request request;
        request.id = 2;
        request.op = raster::op::kProbe;
        // A file name is bytes on POSIX systems: this one is Latin-1
        request.path = fs::path(std::string("/data/caf\xE9.tif"));
        request.out = fs::path(std::string("/tmp/out\xFF/x.webp"));

        const json line = json::parse(raster::encodeRequest(request));
        EXPECT_FALSE(line.contains("path"));
        EXPECT_FALSE(line.contains("out"));
        EXPECT_EQ(Base64::decode(line.at("path64").get<std::string>()), "/data/caf\xE9.tif");

        const Request back = raster::decodeRequest(line.dump());
        EXPECT_EQ(back.path, request.path);
        EXPECT_EQ(back.out, request.out);
    }
#endif

    TEST(RasterProtocol, aRequestAcceptsTheBase64FormOfAPath)
    {
        const std::string line =
            R"({"id":3,"op":"probe","path64":")" + Base64::encode(std::string("/data/a b.tif")) + R"("})";
        const Request request = raster::decodeRequest(line);
        EXPECT_EQ(request.path, io::fromUtf8("/data/a b.tif"));
        EXPECT_TRUE(request.params.is_object());
        EXPECT_TRUE(request.params.empty());
    }

    TEST(RasterProtocol, aRequestThatIsNotOneIsRefused)
    {
        EXPECT_TRUE(refusedRequest(""));
        EXPECT_TRUE(refusedRequest("not json"));
        EXPECT_TRUE(refusedRequest("[1,2]"));
        EXPECT_TRUE(refusedRequest(R"({"op":"probe","path":"/a"})"));              // no id
        EXPECT_TRUE(refusedRequest(R"({"id":"7","op":"probe","path":"/a"})"));    // id is no integer
        EXPECT_TRUE(refusedRequest(R"({"id":1.5,"op":"probe","path":"/a"})"));
        EXPECT_TRUE(refusedRequest(R"({"id":1,"path":"/a"})"));                    // no op
        EXPECT_TRUE(refusedRequest(R"({"id":1,"op":7,"path":"/a"})"));
        EXPECT_TRUE(refusedRequest(R"({"id":1,"op":"probe","path":7})"));
        EXPECT_TRUE(refusedRequest(R"({"id":1,"op":"probe","path":"/a","params":[]})"));
        EXPECT_TRUE(refusedRequest(R"({"id":1,"op":"probe","path":"/a","path64":"L2E="})"));  // both forms
        EXPECT_TRUE(refusedRequest(R"({"id":1,"op":"probe","path64":"not base64!"})"));
        EXPECT_TRUE(refusedRequest(R"({"id":1,"op":"probe","path64":"L2E"})"));  // padding missing
        EXPECT_TRUE(refusedRequest(R"({"id":1,"op":"probe","path64":5})"));
    }

    TEST(RasterProtocol, aRequestMemberTheProtocolDoesNotKnowIsIgnored)
    {
        const Request request = raster::decodeRequest(R"({"id":4,"op":"probe","path":"/a","later":{"x":1}})");
        EXPECT_EQ(request.id, 4);
    }

    TEST(RasterProtocol, theIdOfARefusedRequestIsKnownWhenItHasOne)
    {
        EXPECT_EQ(raster::requestIdOf(R"({"id":12,"op":5})"), std::optional<int64_t>(12));
        EXPECT_EQ(raster::requestIdOf(R"({"id":"12"})"), std::nullopt);
        EXPECT_EQ(raster::requestIdOf("garbage"), std::nullopt);
        EXPECT_EQ(raster::requestIdOf("[1]"), std::nullopt);
    }

    // ------------------------------------------------------------------ responses

    TEST(RasterProtocol, aSuccessSurvivesEncodingAndDecoding)
    {
        const Response response = Response::success(7, json{{"bytes", 1234}});
        const std::string line = raster::encodeResponse(response);
        EXPECT_EQ(line.find('\n'), std::string::npos);

        const Response back = raster::decodeResponse(line);
        EXPECT_TRUE(back.ok);
        EXPECT_EQ(back.id, std::optional<int64_t>(7));
        EXPECT_EQ(back.result, response.result);
    }

    TEST(RasterProtocol, everyErrorCodeTravelsUnderTheNameOfTheProtocol)
    {
        const std::vector<std::pair<ErrorCode, std::string>> codes = {{ErrorCode::Unreadable, "unreadable"},
                                                                      {ErrorCode::Policy, "policy"},
                                                                      {ErrorCode::Limit, "limit"},
                                                                      {ErrorCode::Crashed, "crashed"},
                                                                      {ErrorCode::Timeout, "timeout"},
                                                                      {ErrorCode::NoSpace, "nospace"},
                                                                      {ErrorCode::Invalid, "invalid"},
                                                                      {ErrorCode::Internal, "internal"}};
        for (const auto &[code, name] : codes)
        {
            SCOPED_TRACE(name);
            const std::string line = raster::encodeResponse(Response::failure(5, code, "it failed"));
            EXPECT_EQ(json::parse(line).at("error"), name);
            const Response back = raster::decodeResponse(line);
            EXPECT_FALSE(back.ok);
            EXPECT_EQ(back.error, code);
            EXPECT_EQ(back.message, "it failed");
        }
        EXPECT_EQ(raster::parseErrorCode("nope"), std::nullopt);
    }

    TEST(RasterProtocol, aResponseWithoutAnIdHasANullId)
    {
        const std::string line = raster::encodeResponse(Response::failure(std::nullopt, ErrorCode::Internal, "bad"));
        EXPECT_TRUE(json::parse(line).at("id").is_null());
        EXPECT_EQ(raster::decodeResponse(line).id, std::nullopt);
    }

    TEST(RasterProtocol, aMessageThatIsNotUtf8IsStillAValidLine)
    {
        const std::string line =
            raster::encodeResponse(Response::failure(1, ErrorCode::Unreadable, "bad byte \xFF in a name"));
        const json parsed = json::parse(line); // throws on invalid UTF-8
        EXPECT_NE(parsed.at("message").get<std::string>().find("bad byte"), std::string::npos);
    }

    TEST(RasterProtocol, aLongMessageIsCutAtACharacter)
    {
        // Two-byte characters across the limit: the cut must not leave half of one
        std::string message;
        while (message.size() < 3000)
            message += "\xC3\xA8";
        const Response back =
            raster::decodeResponse(raster::encodeResponse(Response::failure(1, ErrorCode::Internal, message)));
        EXPECT_LE(back.message.size(), raster::kMaxMessageBytes);
        EXPECT_GT(back.message.size(), raster::kMaxMessageBytes - 4);
        EXPECT_EQ(back.message.find("\xEF\xBF\xBD"), std::string::npos) << "no replacement character";
    }

    TEST(RasterProtocol, aResponseThatIsNotOneIsRefused)
    {
        EXPECT_TRUE(refusedResponse(""));
        EXPECT_TRUE(refusedResponse("nope"));
        EXPECT_TRUE(refusedResponse("[]"));
        EXPECT_TRUE(refusedResponse(R"({"id":1})"));                                  // no ok
        EXPECT_TRUE(refusedResponse(R"({"id":1,"ok":"yes"})"));
        EXPECT_TRUE(refusedResponse(R"({"id":"1","ok":true})"));
        EXPECT_TRUE(refusedResponse(R"({"id":1,"ok":true,"result":[1]})"));
        EXPECT_TRUE(refusedResponse(R"({"id":1,"ok":false})"));                       // no error
        EXPECT_TRUE(refusedResponse(R"({"id":1,"ok":false,"error":"bogus"})"));
        EXPECT_TRUE(refusedResponse(R"({"id":1,"ok":false,"error":"policy","message":4})"));
    }

    // `levels` arrays, one inside the other
    std::string nestedArrays(size_t levels)
    {
        return std::string(levels, '[') + std::string(levels, ']');
    }

    // A successful response whose result holds arrays that nest `levels` deep: with the outer
    // object and the result, the line nests two levels more
    std::string responseNesting(size_t levels)
    {
        return R"({"id":1,"ok":true,"result":{"a":)" + nestedArrays(levels) + "}}";
    }

    std::string requestNesting(size_t levels)
    {
        return R"({"id":1,"op":"probe","path":"/a.tif","params":{"a":)" + nestedArrays(levels) + "}}";
    }

    // Copying or writing the JSON of a line recurses once per level, on threads whose stacks may be
    // small: a line that nests deeper than the protocol allows is refused before it is parsed
    TEST(RasterProtocol, aLineThatNestsDeeperThanTheProtocolAllowsIsRefused)
    {
        EXPECT_TRUE(refusedResponse(responseNesting(10000)));
        EXPECT_TRUE(refusedRequest(requestNesting(10000)));
        EXPECT_TRUE(refusedResponse(responseNesting(raster::kMaxNestingDepth - 1)));
        EXPECT_TRUE(refusedRequest(requestNesting(raster::kMaxNestingDepth - 1)));
        EXPECT_FALSE(raster::requestIdOf(requestNesting(10000)).has_value());
        EXPECT_FALSE(raster::decodeProgress(R"({"progress":0.5,"a":)" + nestedArrays(10000) + "}").has_value());
    }

    TEST(RasterProtocol, aLineThatNestsAsDeepAsTheProtocolAllowsIsDecoded)
    {
        const Response response = raster::decodeResponse(responseNesting(raster::kMaxNestingDepth - 2));
        EXPECT_TRUE(response.ok);
        EXPECT_TRUE(response.result.contains("a"));
        const Request request = raster::decodeRequest(requestNesting(raster::kMaxNestingDepth - 2));
        EXPECT_TRUE(request.params.contains("a"));
        EXPECT_EQ(raster::requestIdOf(requestNesting(raster::kMaxNestingDepth - 2)), std::optional<int64_t>(1));
    }

    // Brackets inside a string, escaped quotes included, are text and do not nest
    TEST(RasterProtocol, theBracketsOfAStringDoNotCountAsNesting)
    {
        const std::string brackets = std::string(10000, '[') + "\\\"" + std::string(10000, '{');
        const Response response = raster::decodeResponse(R"({"id":1,"ok":false,"error":"internal","message":")" +
                                                         brackets + R"("})");
        EXPECT_FALSE(response.ok);
        EXPECT_EQ(response.message.substr(0, 3), "[[[");
    }

    // ------------------------------------------------------------------ version

    TEST(RasterProtocol, theVersionLineIsRecognised)
    {
        const auto version = raster::parseVersionOutput("gdal-util 2.0.0 protocol 1.0\n");
        ASSERT_TRUE(version.has_value());
        EXPECT_EQ(version->major, 1);
        EXPECT_EQ(version->minor, 0);
        EXPECT_EQ(raster::toString(*version), "1.0");
        EXPECT_FALSE(raster::parseVersionOutput("gdal-util 2.0.0\n").has_value());
    }

    TEST(RasterProtocol, aHelperIsAcceptedWhenTheMajorVersionIsTheSameAndTheMinorIsNotLower)
    {
        EXPECT_TRUE(raster::isAccepted({raster::kMajorVersion, raster::kMinorVersion}));
        EXPECT_TRUE(raster::isAccepted({raster::kMajorVersion, raster::kMinorVersion + 1}));
        EXPECT_FALSE(raster::isAccepted({raster::kMajorVersion, raster::kMinorVersion - 1}));
        EXPECT_FALSE(raster::isAccepted({raster::kMajorVersion + 1, raster::kMinorVersion}));
        EXPECT_FALSE(raster::isAccepted({raster::kMajorVersion - 1, 9}));
    }

    // ------------------------------------------------------------------ probe

    BasicPolygonGeometry footprint()
    {
        BasicPolygonGeometry polygon;
        polygon.addPoint(9.1, 45.2, 0.0);
        polygon.addPoint(9.2, 45.2, 0.0);
        polygon.addPoint(9.2, 45.3, 0.0);
        polygon.addPoint(9.1, 45.3, 0.0);
        polygon.addPoint(9.1, 45.2, 0.0);
        return polygon;
    }

    TEST(RasterProtocol, aGeoRasterProbeSurvivesEncodingAndDecoding)
    {
        raster::ProbeResult result;
        result.type = "GeoRaster";
        result.isCog = true;
        result.properties = {{"width", 4096},
                             {"height", 2048},
                             {"geotransform", {500000.0, 0.05, 0.0, 5000000.0, 0.0, -0.05}},
                             {"bands", {{{"type", "Byte"}, {"colorInterp", "Red"}}}}};
        result.wkt = R"(PROJCS["WGS 84 / UTM zone 32N",GEOGCS["WGS 84"]])";
        result.polygonGeom = footprint();
        result.pointGeom.addPoint(9.15, 45.25, 0.0);

        const raster::ProbeResult back = raster::probeResultFromJson(json::parse(raster::toJson(result).dump()));
        EXPECT_EQ(back.type, result.type);
        EXPECT_TRUE(back.isCog);
        EXPECT_EQ(back.properties, result.properties);
        EXPECT_EQ(back.wkt, result.wkt);
        ASSERT_EQ(back.polygonGeom.points.size(), 5u);
        EXPECT_DOUBLE_EQ(back.polygonGeom.points[2].x, 9.2);
        EXPECT_DOUBLE_EQ(back.polygonGeom.points[2].y, 45.3);
        ASSERT_EQ(back.pointGeom.points.size(), 1u);
        EXPECT_DOUBLE_EQ(back.pointGeom.points[0].x, 9.15);
    }

    TEST(RasterProtocol, aProbeWithoutFootprintHasNoGeometryMembers)
    {
        raster::ProbeResult result;
        result.type = "Raster";
        const json encoded = raster::toJson(result);
        EXPECT_FALSE(encoded.contains("wkt"));
        EXPECT_FALSE(encoded.contains("pointGeom"));
        EXPECT_FALSE(encoded.contains("polygonGeom"));
        const raster::ProbeResult back = raster::probeResultFromJson(encoded);
        EXPECT_TRUE(back.polygonGeom.empty());
        EXPECT_TRUE(back.pointGeom.empty());
        EXPECT_TRUE(back.wkt.empty());
    }

    TEST(RasterProtocol, aVideoProbeSurvivesEncodingAndDecoding)
    {
        raster::VideoProbe video;
        video.width = 1080;
        video.height = 1920;
        video.duration = 43.5;
        video.frameRate = 29.97;
        video.videoCodec = "hevc";
        video.captureTime = 1739565559000.0;
        video.make = "DJI";
        video.model = "M3T";
        video.hasCover = true;
        video.telemetry = telemetry_source::kDjmd;
        video.protocol = "dvtm_wm265t.proto";
        TelemetrySample fix;
        fix.lat = 55.41391;
        fix.lon = 25.385668;
        fix.absAlt = 294.126;
        fix.altitudeKind = AltitudeKind::Absolute;
        fix.gimbal = {-90.0, -29.3, 0.0};
        fix.drone.yaw = -90.4;
        video.fix = fix;
        video.damaged = 2;

        raster::ProbeResult result;
        result.type = "GeoVideo";
        result.video = video;
        const raster::ProbeResult back = raster::probeResultFromJson(json::parse(raster::toJson(result).dump()));
        ASSERT_TRUE(back.video);
        // What is encoded again from the decoded result is the same
        EXPECT_EQ(raster::toJson(back), raster::toJson(result));
        ASSERT_TRUE(back.video->fix);
        EXPECT_EQ(back.video->fix->altitudeKind, AltitudeKind::Absolute);
        EXPECT_EQ(back.video->fix->gimbal.yaw, -90.0);
        EXPECT_FALSE(back.video->fix->relAlt);
        EXPECT_EQ(back.video->damaged, 2u);

        // A video that was not read, and one with flight data that cannot be decoded
        raster::VideoProbe unread;
        unread.notRead = "no moov box";
        unread.telemetryError = TelemetryError{telemetry_source::kSrt, "none of the 3 samples read can be decoded"};
        result.type = "Video";
        result.video = unread;
        const raster::ProbeResult failed = raster::probeResultFromJson(raster::toJson(result));
        EXPECT_EQ(failed.video->notRead, unread.notRead);
        ASSERT_TRUE(failed.video->telemetryError);
        EXPECT_EQ(failed.video->telemetryError->source, telemetry_source::kSrt);
        EXPECT_FALSE(failed.video->fix);

        // A GeoVideo without its position, a video without what was found of it
        const json geo = {{"type", "GeoVideo"}, {"properties", json::object()}, {"video", json::object()}};
        EXPECT_THROW(raster::probeResultFromJson(geo), ProtocolError);
        EXPECT_THROW(raster::probeResultFromJson({{"type", "Video"}, {"properties", json::object()}}), ProtocolError);
        EXPECT_THROW(raster::probeResultFromJson(
                         {{"type", "Video"}, {"properties", json::object()}, {"video", {{"width", -1}}}}),
                     ProtocolError);
    }

    TEST(RasterProtocol, theParamsAndTheResultOfATrackSurviveEncodingAndDecoding)
    {
        raster::TrackParams params;
        params.source = telemetry_source::kSrt;
        params.sidecar = io::fromUtf8("/data/a b/DJI_0316.SRT");
        params.maxRateHz = 10;
        const raster::TrackParams back = raster::trackParamsFromJson(json::parse(raster::toJson(params).dump()));
        EXPECT_EQ(back.source, params.source);
        EXPECT_EQ(back.sidecar, params.sidecar);
        EXPECT_EQ(back.maxRateHz, params.maxRateHz);

        const raster::TrackResult result = raster::trackResultFromJson(raster::toJson(raster::TrackResult{436, 2, 1}));
        EXPECT_EQ(result.samples, 436u);
        EXPECT_EQ(result.gateDropped, 2u);
        EXPECT_EQ(result.damaged, 1u);

        for (const json &bad : {json::array(), json{{"maxRateHz", 10}}, json{{"source", "djmd"}},
                                json{{"source", "djmd"}, {"maxRateHz", 0}}})
            EXPECT_THROW(raster::trackParamsFromJson(bad), ProtocolError) << bad.dump();
        EXPECT_THROW(raster::trackResultFromJson({{"samples", "all"}}), ProtocolError);
    }

    TEST(RasterProtocol, aProbeThatIsNotOneIsRefused)
    {
        const auto refused = [](const json &result) {
            try
            {
                raster::probeResultFromJson(result);
                return false;
            }
            catch (const ProtocolError &)
            {
                return true;
            }
        };
        EXPECT_TRUE(refused(json::array()));
        EXPECT_TRUE(refused({{"properties", json::object()}}));                              // no type
        EXPECT_TRUE(refused({{"type", "Mesh"}, {"properties", json::object()}}));            // unknown type
        EXPECT_TRUE(refused({{"type", "Raster"}}));                                          // no properties
        EXPECT_TRUE(refused({{"type", "Raster"}, {"properties", 5}}));
        EXPECT_TRUE(refused({{"type", "Raster"}, {"properties", json::object()}, {"isCog", "no"}}));
        EXPECT_TRUE(refused({{"type", "Raster"}, {"properties", json::object()}, {"warning", 7}}));
        EXPECT_TRUE(refused({{"type", "Raster"}, {"properties", json::object()}, {"wkt", 4}}));
        EXPECT_TRUE(refused({{"type", "GeoRaster"}, {"properties", json::object()},
                             {"polygonGeom", {{"type", "Point"}, {"coordinates", {1, 2}}}}}));  // wrong geometry
        EXPECT_TRUE(refused({{"type", "GeoRaster"}, {"properties", json::object()},
                             {"pointGeom", {{"type", "Point"}, {"coordinates", {1}}}}}));
        EXPECT_TRUE(refused({{"type", "GeoRaster"}, {"properties", json::object()},
                             {"pointGeom", {{"type", "Point"}, {"coordinates", {1, "x"}}}}}));
        EXPECT_TRUE(refused({{"type", "GeoRaster"}, {"properties", json::object()},
                             {"polygonGeom", {{"type", "Polygon"}, {"coordinates", json::array()}}}}));
    }

    TEST(RasterProtocol, thePointCloudInfoSurvivesEncodingAndDecoding)
    {
        PointCloudInfo info;
        info.pointCount = 903713;
        info.wktProjection = "PROJCS[\"WGS 84 / UTM zone 15N\"]";
        info.dimensions = {"X", "Y", "Z", "Intensity", "Pulse width"};
        info.bounds = {576662.6, 5188115.1, 156.0, 576767.5, 5188210.8, 169.4};
        info.polyBounds = footprint();
        info.centroid.addPoint(9.15, 45.25, 156.0);
        info.crsStatus = PointCloudCrsStatus::Geographic;
        info.targetCrs = "EPSG:32633";

        const PointCloudInfo back = raster::pointCloudInfoFromJson(json::parse(raster::pointCloudInfoJson(info).dump()));
        EXPECT_EQ(back.crsStatus, PointCloudCrsStatus::Geographic);
        EXPECT_EQ(back.targetCrs, "EPSG:32633");
        EXPECT_EQ(back.pointCount, info.pointCount);
        EXPECT_EQ(back.wktProjection, info.wktProjection);
        EXPECT_EQ(back.dimensions, info.dimensions);
        EXPECT_EQ(back.bounds, info.bounds);
        ASSERT_EQ(back.polyBounds.points.size(), 5u);
        EXPECT_DOUBLE_EQ(back.polyBounds.points[2].y, 45.3);
        ASSERT_EQ(back.centroid.points.size(), 1u);
        EXPECT_DOUBLE_EQ(back.centroid.points[0].z, 156.0);
        EXPECT_TRUE(back.footprintWarning.empty());

        // A cloud without a CRS or bounds: none of their members, and the warning of one without
        // a footprint
        PointCloudInfo bare;
        bare.pointCount = 4;
        bare.dimensions = {"X", "Y", "Z"};
        bare.footprintWarning = "No coordinate transformation from Site to EPSG:4326";
        const json encoded = raster::pointCloudInfoJson(bare);
        for (const char *member : {"wkt", "bounds", "pointGeom", "polygonGeom", "targetCrs"})
            EXPECT_FALSE(encoded.contains(member)) << member;
        EXPECT_EQ(encoded["crsStatus"], "none");
        const PointCloudInfo bareBack = raster::pointCloudInfoFromJson(encoded);
        EXPECT_EQ(bareBack.crsStatus, PointCloudCrsStatus::None);
        EXPECT_TRUE(bareBack.targetCrs.empty());
        EXPECT_TRUE(bareBack.bounds.empty());
        EXPECT_TRUE(bareBack.polyBounds.empty());
        EXPECT_EQ(bareBack.footprintWarning, bare.footprintWarning);
    }

    TEST(RasterProtocol, aPointCloudInfoThatIsNotOneIsRefused)
    {
        const auto refused = [](const json &result) {
            try
            {
                raster::pointCloudInfoFromJson(result);
                return false;
            }
            catch (const ProtocolError &)
            {
                return true;
            }
        };
        const json ok = {{"pointCount", 3}, {"dimensions", {"X", "Y", "Z"}}, {"crsStatus", "local"}};
        EXPECT_FALSE(refused(ok));
        EXPECT_TRUE(refused(json::array()));
        EXPECT_TRUE(refused({{"dimensions", {"X"}}}));                       // no count
        EXPECT_TRUE(refused({{"pointCount", -1}, {"dimensions", {"X"}}}));   // not a count
        EXPECT_TRUE(refused({{"pointCount", 1.5}, {"dimensions", {"X"}}}));
        EXPECT_TRUE(refused({{"pointCount", 3}}));                           // no dimensions
        EXPECT_TRUE(refused({{"pointCount", 3}, {"dimensions", "X"}}));
        EXPECT_TRUE(refused({{"pointCount", 3}, {"dimensions", {1}}}));
        json bad = ok;
        bad["wkt"] = 4;
        EXPECT_TRUE(refused(bad));
        bad = ok;
        bad["bounds"] = {1, 2, 3};
        EXPECT_TRUE(refused(bad));
        bad["bounds"] = {1, 2, 3, 4, 5, "6"};
        EXPECT_TRUE(refused(bad));
        bad = ok;
        bad["polygonGeom"] = {{"type", "Point"}};
        EXPECT_TRUE(refused(bad));
        bad = ok;
        bad["warning"] = json::object();
        EXPECT_TRUE(refused(bad));
        // The status of the CRS, which a helper of 1.4 always gives, and the target
        bad = ok;
        bad.erase("crsStatus");
        EXPECT_TRUE(refused(bad));
        bad["crsStatus"] = "Geographic";
        EXPECT_TRUE(refused(bad));
        bad["crsStatus"] = 1;
        EXPECT_TRUE(refused(bad));
        bad = ok;
        bad["targetCrs"] = 32633;
        EXPECT_TRUE(refused(bad));
    }

    TEST(RasterProtocol, theTargetCrsOfACopcAndItsResultSurviveEncodingAndDecoding)
    {
        raster::CopcParams params;
        params.inputs = {io::fromUtf8("/data/b.laz")};
        params.threads = 4;
        params.targetCrs = "EPSG:6346+5703";
        const raster::CopcParams back = raster::copcParamsFromJson(raster::toJson(params));
        EXPECT_EQ(back.inputs, params.inputs);
        EXPECT_EQ(back.threads, params.threads);
        EXPECT_EQ(back.targetCrs, "EPSG:6346+5703");
        // No target: the member is left out, and the COPC keeps the CRS of its clouds
        EXPECT_FALSE(raster::toJson(raster::CopcParams()).contains("targetCrs"));
        EXPECT_TRUE(raster::copcParamsFromJson(json::object()).targetCrs.empty());
        EXPECT_THROW(raster::copcParamsFromJson({{"targetCrs", 32633}}), ProtocolError);
        EXPECT_FALSE(back.dropCrs);
        EXPECT_FALSE(raster::toJson(params).contains("dropCrs"));

        // A COPC without the CRS of its clouds
        raster::CopcParams drop;
        drop.dropCrs = true;
        EXPECT_EQ(raster::toJson(drop)["dropCrs"], true);
        EXPECT_TRUE(raster::copcParamsFromJson(raster::toJson(drop)).dropCrs);
        EXPECT_THROW(raster::copcParamsFromJson({{"dropCrs", "yes"}}), ProtocolError);
        EXPECT_THROW(raster::copcParamsFromJson({{"dropCrs", true}, {"targetCrs", "EPSG:32633"}}), ProtocolError);

        raster::CopcResult result;
        result.transformed = true;
        result.maxNodePoints = 214000;
        result.warnings = {"degenerate octree: 2718009 points in one node"};
        const raster::CopcResult resultBack = raster::copcResultFromJson(json::parse(raster::toJson(result).dump()));
        EXPECT_TRUE(resultBack.transformed);
        EXPECT_EQ(resultBack.maxNodePoints, std::optional<uint64_t>(214000));
        EXPECT_EQ(resultBack.warnings, result.warnings);
        EXPECT_FALSE(raster::copcResultFromJson(raster::toJson(raster::CopcResult())).maxNodePoints.has_value());

        for (const json &bad : {json::array(), json{{"warnings", json::array()}}, json{{"transformed", true}},
                                json{{"transformed", 1}, {"warnings", json::array()}},
                                json{{"transformed", true}, {"warnings", {1}}},
                                json{{"transformed", true}, {"warnings", json::array()}, {"maxNodePoints", -1}}})
            EXPECT_THROW(raster::copcResultFromJson(bad), ProtocolError) << bad.dump();
    }

    TEST(RasterProtocol, theParamsOfAProbeSurviveEncodingAndDecoding)
    {
        raster::ProbeParams params;
        params.kind = raster::ProbeKind::Vector;
        params.source = io::fromUtf8("/data/plan.dwg");
        params.converted = true;
        const raster::ProbeParams back = raster::probeParamsFromJson(raster::toJson(params));
        EXPECT_EQ(back.kind, raster::ProbeKind::Vector);
        EXPECT_EQ(back.source, params.source);
        EXPECT_TRUE(back.converted);

        raster::ProbeParams video;
        video.kind = raster::ProbeKind::Video;
        EXPECT_EQ(raster::probeParamsFromJson(raster::toJson(video)).kind, raster::ProbeKind::Video);

        const raster::ProbeParams plain = raster::probeParamsFromJson(raster::toJson(raster::ProbeParams()));
        EXPECT_EQ(plain.kind, raster::ProbeKind::Raster);
        EXPECT_TRUE(plain.source.empty());
        EXPECT_FALSE(plain.converted);

        // The sidecar the host decided on: undecided, none counts, or the one named
        EXPECT_FALSE(back.sidecarDecided);
        params.sidecarDecided = true;
        const raster::ProbeParams none = raster::probeParamsFromJson(raster::toJson(params));
        EXPECT_TRUE(none.sidecarDecided);
        EXPECT_TRUE(none.sidecar.empty());
        params.sidecar = io::fromUtf8("/data/a b/site.prj");
        const raster::ProbeParams one = raster::probeParamsFromJson(raster::toJson(params));
        EXPECT_TRUE(one.sidecarDecided);
        EXPECT_EQ(one.sidecar, params.sidecar);
    }

    TEST(RasterProtocol, theParamsOfAProbeThatAreNotOnesAreRefused)
    {
        EXPECT_THROW(raster::probeParamsFromJson(json::object()), ProtocolError);                 // no kind
        EXPECT_THROW(raster::probeParamsFromJson({{"kind", "mesh"}}), ProtocolError);
        EXPECT_THROW(raster::probeParamsFromJson({{"kind", "raster"}, {"converted", 1}}), ProtocolError);
        EXPECT_THROW(raster::probeParamsFromJson(json::array()), ProtocolError);
    }

    // ------------------------------------------------------------------ thumbnail

    TEST(RasterProtocol, theParamsOfAThumbnailSurviveEncodingAndDecoding)
    {
        raster::ThumbnailParams params;
        params.size = 512;
        params.vis = ThumbVisParams{"false-color", "4,3,2", "NDVI", "RGBNRe", "rdylgn", "0,0.8", std::nullopt};

        const raster::ThumbnailParams back = raster::thumbnailParamsFromJson(json::parse(raster::toJson(params).dump()));
        EXPECT_EQ(back.size, 512);
        ASSERT_TRUE(back.vis.has_value());
        EXPECT_EQ(back.vis->preset, "false-color");
        EXPECT_EQ(back.vis->bands, "4,3,2");
        EXPECT_EQ(back.vis->formula, "NDVI");
        EXPECT_EQ(back.vis->bandFilter, "RGBNRe");
        EXPECT_EQ(back.vis->colormap, "rdylgn");
        EXPECT_EQ(back.vis->rescale, "0,0.8");

        const raster::ThumbnailParams plain = raster::thumbnailParamsFromJson(plainThumbnailParams());
        EXPECT_EQ(plain.size, 256);
        EXPECT_FALSE(plain.vis.has_value());
        // The rendering with visualisation parameters differs from the plain one even when all
        // of them are empty, so the difference has to reach the helper
        params.vis = ThumbVisParams();
        EXPECT_TRUE(raster::thumbnailParamsFromJson(raster::toJson(params)).vis.has_value());
    }

    TEST(RasterProtocol, theParamsOfAThumbnailThatAreNotOnesAreRefused)
    {
        EXPECT_THROW(raster::thumbnailParamsFromJson(json::object()), ProtocolError);              // no size
        EXPECT_THROW(raster::thumbnailParamsFromJson({{"size", "big"}}), ProtocolError);
        EXPECT_THROW(raster::thumbnailParamsFromJson({{"size", 1.5}}), ProtocolError);
        EXPECT_THROW(raster::thumbnailParamsFromJson({{"size", 64}, {"vis", 3}}), ProtocolError);
        EXPECT_THROW(raster::thumbnailParamsFromJson({{"size", 64}, {"vis", {{"bands", 4}}}}), ProtocolError);
    }
}
