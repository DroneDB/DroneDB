/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#include "raster_protocol.h"

#include <cmath>
#include <limits>
#include <utility>

#include "../../vendor/base64/base64.h"
#include "mio.h"

namespace ddb
{
    namespace raster
    {
        namespace
        {
            constexpr const char *kTypeGeoRaster = "GeoRaster";
            constexpr const char *kTypeRaster = "Raster";
            constexpr const char *kTypeVector = "Vector";
            constexpr const char *kTypeVideo = "Video";
            constexpr const char *kTypeGeoVideo = "GeoVideo";

            // Whether the bytes are text a JSON string can hold: nlohmann's own check, the one
            // that decides whether dump() accepts them
            bool isJsonText(const std::string &text)
            {
                try
                {
                    (void)json(text).dump();
                    return true;
                }
                catch (const json::type_error &)
                {
                    return false;
                }
            }

            // Sets `name` to the text when it is UTF-8, else `name`64 to its base64: file names
            // are bytes, not always text
            void setText(json &object, const std::string &name, const std::string &text)
            {
                if (isJsonText(text))
                    object[name] = text;
                else
                    object[name + "64"] = Base64::encode(text);
            }

            const json *member(const json &object, const char *name)
            {
                const auto it = object.find(name);
                return it == object.end() || it->is_null() ? nullptr : &*it;
            }

            // The text of `name` or `name`64 (either, never both); nullopt when neither is there
            std::optional<std::string> getText(const json &object, const std::string &name)
            {
                const json *plain = member(object, name.c_str());
                const json *encoded = member(object, (name + "64").c_str());
                if (plain && encoded)
                    throw ProtocolError("both " + name + " and " + name + "64 are given");
                if (plain)
                {
                    if (!plain->is_string())
                        throw ProtocolError("'" + name + "' is not a string");
                    return plain->get<std::string>();
                }
                if (encoded)
                {
                    if (!encoded->is_string())
                        throw ProtocolError("'" + name + "64' is not a string");
                    const std::string text = encoded->get<std::string>();
                    // Only the canonical form (padded, in the alphabet) is base64 here: decoding and
                    // encoding again gives the text back exactly then
                    const std::string bytes = Base64::decode(text);
                    if (Base64::encode(bytes) != text)
                        throw ProtocolError("'" + name + "64' is not base64");
                    return bytes;
                }
                return std::nullopt;
            }

            fs::path getPath(const json &object, const std::string &name)
            {
                const auto text = getText(object, name);
                return text ? io::fromUtf8(*text) : fs::path();
            }

            // Whether the arrays and objects of the text nest deeper than the protocol allows,
            // counted without parsing: brackets inside strings do not count, and a text that is
            // not JSON is left to the parser
            bool nestsTooDeep(std::string_view text)
            {
                size_t depth = 0;
                bool inString = false;
                bool escaped = false;
                for (const char c : text)
                {
                    if (inString)
                    {
                        if (escaped)
                            escaped = false;
                        else if (c == '\\')
                            escaped = true;
                        else if (c == '"')
                            inString = false;
                    }
                    else if (c == '"')
                        inString = true;
                    else if (c == '[' || c == '{')
                    {
                        if (++depth > kMaxNestingDepth)
                            return true;
                    }
                    else if ((c == ']' || c == '}') && depth > 0)
                        depth--;
                }
                return false;
            }

            json parseObject(std::string_view line, const char *what)
            {
                if (nestsTooDeep(line))
                    throw ProtocolError(std::string(what) + " nests deeper than " + std::to_string(kMaxNestingDepth) +
                                        " levels");
                json parsed = json::parse(line.begin(), line.end(), nullptr, false);
                if (parsed.is_discarded())
                    throw ProtocolError(std::string("not a valid JSON line: ") + what);
                if (!parsed.is_object())
                    throw ProtocolError(std::string(what) + " is not a JSON object");
                return parsed;
            }

            std::optional<int64_t> readId(const json &object)
            {
                const json *id = member(object, "id");
                if (!id)
                    return std::nullopt;
                if (!id->is_number_integer())
                    throw ProtocolError("'id' is not an integer");
                return id->get<int64_t>();
            }

            const json &required(const json &object, const char *name)
            {
                const json *value = member(object, name);
                if (!value)
                    throw ProtocolError(std::string("'") + name + "' is missing");
                return *value;
            }

            // The boolean `name` of object, `absent` when it is not there
            bool optionalBool(const json &object, const char *name, bool absent)
            {
                const json *value = member(object, name);
                if (!value)
                    return absent;
                if (!value->is_boolean())
                    throw ProtocolError(std::string("'") + name + "' is not a boolean");
                return value->get<bool>();
            }

            std::string requiredString(const json &object, const char *name)
            {
                const json &value = required(object, name);
                if (!value.is_string())
                    throw ProtocolError(std::string("'") + name + "' is not a string");
                return value.get<std::string>();
            }

            // The longest prefix of `text` that is at most `limit` bytes and does not end inside
            // a UTF-8 sequence
            std::string cutAtCharacter(const std::string &text, size_t limit)
            {
                if (text.size() <= limit)
                    return text;
                size_t end = limit;
                while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80)
                    end--;
                return text.substr(0, end);
            }

            // ---- numbers that may be absent

            void setNumber(json &object, const char *name, const std::optional<double> &value)
            {
                if (value)
                    object[name] = *value;
            }

            std::optional<double> optionalNumber(const json &object, const char *name)
            {
                const json *value = member(object, name);
                if (!value)
                    return std::nullopt;
                if (!value->is_number() || !std::isfinite(value->get<double>()))
                    throw ProtocolError(std::string("'") + name + "' is not a finite number");
                return value->get<double>();
            }

            double requiredNumber(const json &object, const char *name)
            {
                const auto value = optionalNumber(object, name);
                if (!value)
                    throw ProtocolError(std::string("'") + name + "' is missing");
                return *value;
            }

            // A whole number that is not negative, `absent` when it is not there
            uint64_t optionalCount(const json &object, const char *name, uint64_t absent)
            {
                const json *value = member(object, name);
                if (!value)
                    return absent;
                if (!value->is_number_unsigned())
                    throw ProtocolError(std::string("'") + name + "' is not a whole number from 0 up");
                return value->get<uint64_t>();
            }

            std::string optionalString(const json &object, const char *name)
            {
                return member(object, name) ? requiredString(object, name) : std::string();
            }

            // ---- video

            // The angles of an attitude, each as "<prefix>Yaw", "<prefix>Pitch" and "<prefix>Roll"
            void setAttitude(json &object, const std::string &prefix, const Attitude &attitude)
            {
                setNumber(object, (prefix + "Yaw").c_str(), attitude.yaw);
                setNumber(object, (prefix + "Pitch").c_str(), attitude.pitch);
                setNumber(object, (prefix + "Roll").c_str(), attitude.roll);
            }

            Attitude attitudeFromJson(const json &object, const std::string &prefix)
            {
                return {optionalNumber(object, (prefix + "Yaw").c_str()),
                        optionalNumber(object, (prefix + "Pitch").c_str()),
                        optionalNumber(object, (prefix + "Roll").c_str())};
            }

            json fixJson(const TelemetrySample &fix)
            {
                json out = {{"lat", fix.lat}, {"lon", fix.lon}};
                setNumber(out, "absAlt", fix.absAlt);
                setNumber(out, "relAlt", fix.relAlt);
                if (fix.altitudeKind)
                    out["altitudeKind"] = altitudeKindName(*fix.altitudeKind);
                setAttitude(out, "gimbal", fix.gimbal);
                setAttitude(out, "drone", fix.drone);
                return out;
            }

            TelemetrySample fixFromJson(const json &fix)
            {
                if (!fix.is_object())
                    throw ProtocolError("'fix' is not an object");
                TelemetrySample out;
                out.lat = requiredNumber(fix, "lat");
                out.lon = requiredNumber(fix, "lon");
                out.absAlt = optionalNumber(fix, "absAlt");
                out.relAlt = optionalNumber(fix, "relAlt");
                if (member(fix, "altitudeKind"))
                {
                    const std::string name = requiredString(fix, "altitudeKind");
                    for (const AltitudeKind kind :
                         {AltitudeKind::Absolute, AltitudeKind::AboveTakeoff, AltitudeKind::Unknown})
                        if (name == altitudeKindName(kind))
                            out.altitudeKind = kind;
                    if (!out.altitudeKind)
                        throw ProtocolError("unknown altitude kind '" + name + "'");
                }
                out.gimbal = attitudeFromJson(fix, "gimbal");
                out.drone = attitudeFromJson(fix, "drone");
                return out;
            }

            json videoJson(const VideoProbe &video)
            {
                json out = {{"width", video.width}, {"height", video.height}, {"hasCover", video.hasCover}};
                setNumber(out, "duration", video.duration);
                setNumber(out, "frameRate", video.frameRate);
                setNumber(out, "captureTime", video.captureTime);
                for (const auto &[name, text] :
                     {std::pair{"videoCodec", &video.videoCodec}, std::pair{"make", &video.make},
                      std::pair{"model", &video.model}, std::pair{"telemetry", &video.telemetry},
                      std::pair{"protocol", &video.protocol}})
                    if (!text->empty())
                        out[name] = *text;
                if (video.fix)
                    out["fix"] = fixJson(*video.fix);
                if (video.damaged > 0)
                    out["damaged"] = video.damaged;
                if (video.telemetryError)
                    out["telemetryError"] = {
                        {"source", video.telemetryError->source},
                        {"reason", cutAtCharacter(video.telemetryError->reason, kMaxMessageBytes)}};
                if (!video.notRead.empty())
                    out["notRead"] = cutAtCharacter(video.notRead, kMaxMessageBytes);
                return out;
            }

            VideoProbe videoFromJson(const json &video)
            {
                if (!video.is_object())
                    throw ProtocolError("'video' is not an object");
                VideoProbe out;
                out.width = static_cast<uint32_t>(optionalCount(video, "width", 0));
                out.height = static_cast<uint32_t>(optionalCount(video, "height", 0));
                out.hasCover = optionalBool(video, "hasCover", false);
                out.duration = optionalNumber(video, "duration");
                out.frameRate = optionalNumber(video, "frameRate");
                out.captureTime = optionalNumber(video, "captureTime");
                out.videoCodec = optionalString(video, "videoCodec");
                out.make = optionalString(video, "make");
                out.model = optionalString(video, "model");
                out.telemetry = optionalString(video, "telemetry");
                out.protocol = optionalString(video, "protocol");
                if (const json *fix = member(video, "fix"))
                    out.fix = fixFromJson(*fix);
                out.damaged = optionalCount(video, "damaged", 0);
                if (const json *error = member(video, "telemetryError"))
                {
                    if (!error->is_object())
                        throw ProtocolError("'telemetryError' is not an object");
                    out.telemetryError = TelemetryError{requiredString(*error, "source"),
                                                        requiredString(*error, "reason")};
                }
                out.notRead = optionalString(video, "notRead");
                return out;
            }

            // ---- geometry

            json coordinateOf(const Point &p)
            {
                return json::array({p.x, p.y, p.z});
            }

            Point pointFromJson(const json &coordinate)
            {
                if (!coordinate.is_array() || (coordinate.size() != 2 && coordinate.size() != 3))
                    throw ProtocolError("a coordinate is not an array of 2 or 3 numbers");
                for (const auto &n : coordinate)
                    if (!n.is_number())
                        throw ProtocolError("a coordinate holds a value that is not a number");
                return Point(coordinate[0].get<double>(), coordinate[1].get<double>(),
                             coordinate.size() == 3 ? coordinate[2].get<double>() : 0.0);
            }

            json pointGeometryJson(const BasicPointGeometry &geometry)
            {
                return {{"type", "Point"}, {"coordinates", coordinateOf(geometry.points.front())}};
            }

            json polygonGeometryJson(const BasicPolygonGeometry &geometry)
            {
                json ring = json::array();
                for (const auto &p : geometry.points)
                    ring.push_back(coordinateOf(p));
                return {{"type", "Polygon"}, {"coordinates", json::array({ring})}};
            }

            const json &coordinatesOf(const json &geometry, const char *type)
            {
                if (!geometry.is_object() || requiredString(geometry, "type") != type)
                    throw ProtocolError(std::string("a geometry is not a ") + type);
                const json &coordinates = required(geometry, "coordinates");
                if (!coordinates.is_array())
                    throw ProtocolError("'coordinates' is not an array");
                return coordinates;
            }

            BasicPointGeometry pointGeometryFromJson(const json &geometry)
            {
                BasicPointGeometry result;
                const Point p = pointFromJson(coordinatesOf(geometry, "Point"));
                result.addPoint(p.x, p.y, p.z);
                return result;
            }

            BasicPolygonGeometry polygonGeometryFromJson(const json &geometry)
            {
                BasicPolygonGeometry result;
                const json &rings = coordinatesOf(geometry, "Polygon");
                if (rings.size() != 1 || !rings[0].is_array())
                    throw ProtocolError("a Polygon holds one ring");
                for (const auto &coordinate : rings[0])
                {
                    const Point p = pointFromJson(coordinate);
                    result.addPoint(p.x, p.y, p.z);
                }
                return result;
            }
        } // namespace

        std::optional<Version> parseVersionOutput(std::string_view output)
        {
            return exif::protocol::parseVersionOutput(output);
        }

        bool isAccepted(const Version &helper)
        {
            return helper.major == kMajorVersion && helper.minor >= kMinorVersion;
        }

        std::string toString(const Version &version)
        {
            return exif::protocol::toString(version);
        }

        const char *toString(ErrorCode code)
        {
            switch (code)
            {
            case ErrorCode::Unreadable:
                return "unreadable";
            case ErrorCode::Policy:
                return "policy";
            case ErrorCode::Limit:
                return "limit";
            case ErrorCode::Crashed:
                return "crashed";
            case ErrorCode::Timeout:
                return "timeout";
            case ErrorCode::NoSpace:
                return "nospace";
            case ErrorCode::Invalid:
                return "invalid";
            case ErrorCode::Internal:
                return "internal";
            }
            return "internal";
        }

        std::optional<ErrorCode> parseErrorCode(std::string_view name)
        {
            for (const ErrorCode code : {ErrorCode::Unreadable, ErrorCode::Policy, ErrorCode::Limit, ErrorCode::Crashed,
                                         ErrorCode::Timeout, ErrorCode::NoSpace, ErrorCode::Invalid,
                                         ErrorCode::Internal})
            {
                if (name == toString(code))
                    return code;
            }
            return std::nullopt;
        }

        bool isHelperOperation(std::string_view name)
        {
            return name == op::kMask || name == op::kRasterShapes || name == op::kResizeImages || name == op::kMergeBands ||
                   name == op::kMergePreview || name == op::kAlign || name == op::kAlignValidation ||
                   name == op::kStatistics || name == op::kValidate || name == op::kConvertModel ||
                   name == op::kCrsProbe || name == op::kSetCrs;
        }

        bool outIsFolder(std::string_view name)
        {
            return name == op::kVector || name == op::kResizeImages || name == op::kConvertModel;
        }

        const char *toString(ProbeKind kind)
        {
            switch (kind)
            {
            case ProbeKind::Raster:
                return "raster";
            case ProbeKind::Vector:
                return "vector";
            case ProbeKind::Video:
                return "video";
            }
            return "raster";
        }

        // ---- requests and responses

        std::string encodeRequest(const Request &request)
        {
            json line = {{"id", request.id}, {"op", request.op}};
            setText(line, "path", io::toUtf8(request.path));
            if (!request.out.empty())
                setText(line, "out", io::toUtf8(request.out));
            line["params"] = request.params;
            // ASCII, every other character as a \u escape of JSON: a build sends the request on
            // the command line, which Windows passes to the program in its ANSI code page, so a
            // path with "à" or "é" in UTF-8 reached the helper as other bytes, not JSON
            return line.dump(-1, ' ', true);
        }

        std::optional<int64_t> requestIdOf(std::string_view line)
        {
            if (nestsTooDeep(line))
                return std::nullopt;
            const json parsed = json::parse(line.begin(), line.end(), nullptr, false);
            if (!parsed.is_object())
                return std::nullopt;
            const json *id = member(parsed, "id");
            if (!id || !id->is_number_integer())
                return std::nullopt;
            return id->get<int64_t>();
        }

        Request decodeRequest(std::string_view line)
        {
            const json parsed = parseObject(line, "the request");
            Request request;
            const auto id = readId(parsed);
            if (!id)
                throw ProtocolError("'id' is missing");
            request.id = *id;
            request.op = requiredString(parsed, "op");
            request.path = getPath(parsed, "path");
            request.out = getPath(parsed, "out");
            if (const json *params = member(parsed, "params"))
            {
                if (!params->is_object())
                    throw ProtocolError("'params' is not an object");
                request.params = *params;
            }
            return request;
        }

        Response Response::success(std::optional<int64_t> id, json result)
        {
            Response response;
            response.id = id;
            response.ok = true;
            response.result = std::move(result);
            return response;
        }

        Response Response::failure(std::optional<int64_t> id, ErrorCode error, std::string message)
        {
            Response response;
            response.id = id;
            response.ok = false;
            response.error = error;
            response.message = std::move(message);
            return response;
        }

        std::string encodeResponse(const Response &response)
        {
            json line = {{"id", response.id ? json(*response.id) : json(nullptr)}, {"ok", response.ok}};
            if (response.ok)
            {
                line["result"] = response.result;
            }
            else
            {
                line["error"] = toString(response.error);
                line["message"] = cutAtCharacter(response.message, kMaxMessageBytes);
            }
            // A message holds bytes of GDAL's or the system's choosing: whatever is not UTF-8 in it is
            // replaced instead of failing the whole response
            return line.dump(-1, ' ', false, json::error_handler_t::replace);
        }

        // The response of a parsed line
        // @throws ProtocolError
        static Response responseOf(const json &parsed)
        {
            Response response;
            response.id = readId(parsed);
            const json &ok = required(parsed, "ok");
            if (!ok.is_boolean())
                throw ProtocolError("'ok' is not a boolean");
            response.ok = ok.get<bool>();
            if (response.ok)
            {
                if (const json *result = member(parsed, "result"))
                {
                    if (!result->is_object())
                        throw ProtocolError("'result' is not an object");
                    response.result = *result;
                }
                return response;
            }

            const std::string error = requiredString(parsed, "error");
            const auto code = parseErrorCode(error);
            if (!code)
                throw ProtocolError("unknown error code '" + error + "'");
            response.error = *code;
            if (const json *message = member(parsed, "message"))
            {
                if (!message->is_string())
                    throw ProtocolError("'message' is not a string");
                response.message = message->get<std::string>();
            }
            return response;
        }

        Response decodeResponse(std::string_view line)
        {
            return responseOf(parseObject(line, "the response"));
        }

        std::optional<Response> responseOfOutputLine(std::string_view line)
        {
            if (line.empty() || line.front() != '{')
                return std::nullopt;
            if (nestsTooDeep(line))
                throw ProtocolError("a line of the output nests deeper than " + std::to_string(kMaxNestingDepth) +
                                    " levels");
            const json parsed = json::parse(line.begin(), line.end(), nullptr, false);
            if (!parsed.is_object() || !parsed.contains("ok"))
                return std::nullopt;
            return responseOf(parsed);
        }

        // ---- probe

        json toJson(const ProbeParams &params)
        {
            json result = {{"kind", toString(params.kind)}};
            if (!params.source.empty())
                setText(result, "source", io::toUtf8(params.source));
            if (params.converted)
                result["converted"] = true;
            if (params.sidecarDecided)
                setText(result, "sidecar", io::toUtf8(params.sidecar));
            return result;
        }

        ProbeParams probeParamsFromJson(const json &params)
        {
            if (!params.is_object())
                throw ProtocolError("the probe params are not an object");
            ProbeParams result;
            const std::string kind = requiredString(params, "kind");
            bool known = false;
            for (const ProbeKind candidate : {ProbeKind::Raster, ProbeKind::Vector, ProbeKind::Video})
                if (kind == toString(candidate))
                {
                    result.kind = candidate;
                    known = true;
                }
            if (!known)
                throw ProtocolError("unknown probe kind '" + kind + "'");
            result.source = getPath(params, "source");
            result.converted = optionalBool(params, "converted", false);
            if (const auto sidecar = getText(params, "sidecar"))
            {
                result.sidecarDecided = true;
                result.sidecar = io::fromUtf8(*sidecar);
            }
            return result;
        }

        json toJson(const ProbeResult &result)
        {
            json out = {{"type", result.type}, {"isCog", result.isCog}, {"properties", result.properties}};
            if (!result.wkt.empty())
                out["wkt"] = result.wkt;
            if (!result.pointGeom.empty())
                out["pointGeom"] = pointGeometryJson(result.pointGeom);
            if (!result.polygonGeom.empty())
                out["polygonGeom"] = polygonGeometryJson(result.polygonGeom);
            if (!result.warning.empty())
                out["warning"] = cutAtCharacter(result.warning, kMaxMessageBytes);
            if (result.video)
                out["video"] = videoJson(*result.video);
            return out;
        }

        ProbeResult probeResultFromJson(const json &result)
        {
            if (!result.is_object())
                throw ProtocolError("the probe result is not an object");
            ProbeResult out;
            out.type = requiredString(result, "type");
            const bool isVideo = out.type == kTypeVideo || out.type == kTypeGeoVideo;
            if (!isVideo && out.type != kTypeGeoRaster && out.type != kTypeRaster && out.type != kTypeVector)
                throw ProtocolError("unknown probe type '" + out.type + "'");

            out.isCog = optionalBool(result, "isCog", false);
            const json &properties = required(result, "properties");
            if (!properties.is_object())
                throw ProtocolError("'properties' is not an object");
            out.properties = properties;

            if (const json *wkt = member(result, "wkt"))
            {
                if (!wkt->is_string())
                    throw ProtocolError("'wkt' is not a string");
                out.wkt = wkt->get<std::string>();
            }
            if (const json *point = member(result, "pointGeom"))
                out.pointGeom = pointGeometryFromJson(*point);
            if (const json *polygon = member(result, "polygonGeom"))
                out.polygonGeom = polygonGeometryFromJson(*polygon);
            if (const json *warning = member(result, "warning"))
            {
                if (!warning->is_string())
                    throw ProtocolError("'warning' is not a string");
                out.warning = cutAtCharacter(warning->get<std::string>(), kMaxMessageBytes);
            }
            if (isVideo)
            {
                out.video = videoFromJson(required(result, "video"));
                if (out.type == kTypeGeoVideo && (!out.video->fix || out.video->telemetry.empty()))
                    throw ProtocolError("a GeoVideo has a source of flight data and its first position");
            }
            return out;
        }

        // ---- thumbnail

        namespace
        {
            // The visualisation parameters by their member name, to read and write them with one list
            struct VisMember
            {
                const char *name;
                std::string ThumbVisParams::*field;
            };

            constexpr VisMember kVisMembers[] = {
                {"preset", &ThumbVisParams::preset},         {"bands", &ThumbVisParams::bands},
                {"formula", &ThumbVisParams::formula},       {"bandFilter", &ThumbVisParams::bandFilter},
                {"colormap", &ThumbVisParams::colormap},     {"rescale", &ThumbVisParams::rescale}};
        } // namespace

        bool needsThermalTags(const ThumbnailParams &params)
        {
            return params.vis && !params.vis->formula.empty() && params.vis->bandFilter.empty();
        }

        json pointCloudInfoJson(const PointCloudInfo &info)
        {
            json out = {{"pointCount", static_cast<uint64_t>(info.pointCount)}, {"dimensions", info.dimensions}};
            if (!info.wktProjection.empty())
                out["wkt"] = info.wktProjection;
            if (info.bounds.size() == 6)
                out["bounds"] = info.bounds;
            if (!info.centroid.empty())
                out["pointGeom"] = pointGeometryJson(info.centroid);
            if (!info.polyBounds.empty())
                out["polygonGeom"] = polygonGeometryJson(info.polyBounds);
            if (!info.footprintWarning.empty())
                out["warning"] = cutAtCharacter(info.footprintWarning, kMaxMessageBytes);
            out["crsStatus"] = toString(info.crsStatus);
            if (!info.targetCrs.empty())
                out["targetCrs"] = info.targetCrs;
            return out;
        }

        PointCloudInfo pointCloudInfoFromJson(const json &result)
        {
            if (!result.is_object())
                throw ProtocolError("the point cloud info is not an object");
            PointCloudInfo out;
            const json &count = required(result, "pointCount");
            if (!count.is_number_integer() || (!count.is_number_unsigned() && count.get<int64_t>() < 0))
                throw ProtocolError("'pointCount' is not a count");
            out.pointCount = static_cast<size_t>(count.get<uint64_t>());

            const json &dimensions = required(result, "dimensions");
            if (!dimensions.is_array())
                throw ProtocolError("'dimensions' is not an array");
            for (const auto &d : dimensions)
            {
                if (!d.is_string())
                    throw ProtocolError("a dimension is not a string");
                out.dimensions.push_back(d.get<std::string>());
            }
            if (const json *wkt = member(result, "wkt"))
            {
                if (!wkt->is_string())
                    throw ProtocolError("'wkt' is not a string");
                out.wktProjection = wkt->get<std::string>();
            }
            if (const json *bounds = member(result, "bounds"))
            {
                if (!bounds->is_array() || bounds->size() != 6)
                    throw ProtocolError("'bounds' is not an array of 6 numbers");
                for (const auto &v : *bounds)
                {
                    if (!v.is_number())
                        throw ProtocolError("'bounds' holds a value that is not a number");
                    out.bounds.push_back(v.get<double>());
                }
            }
            if (const json *point = member(result, "pointGeom"))
                out.centroid = pointGeometryFromJson(*point);
            if (const json *polygon = member(result, "polygonGeom"))
                out.polyBounds = polygonGeometryFromJson(*polygon);
            if (const json *warning = member(result, "warning"))
            {
                if (!warning->is_string())
                    throw ProtocolError("'warning' is not a string");
                out.footprintWarning = cutAtCharacter(warning->get<std::string>(), kMaxMessageBytes);
            }
            const json &status = required(result, "crsStatus");
            const auto parsedStatus = status.is_string() ? parsePointCloudCrsStatus(status.get<std::string>()) : std::nullopt;
            if (!parsedStatus)
                throw ProtocolError("'crsStatus' is not a status of a coordinate system");
            out.crsStatus = *parsedStatus;
            if (const json *target = member(result, "targetCrs"))
            {
                if (!target->is_string())
                    throw ProtocolError("'targetCrs' is not a string");
                out.targetCrs = target->get<std::string>();
            }
            return out;
        }

        json toJson(const CloudSampleParams &params)
        {
            return {{"shift", params.shift}, {"limit", static_cast<uint64_t>(params.limit)}};
        }

        CloudSampleParams cloudSampleParamsFromJson(const json &params)
        {
            if (!params.is_object())
                throw ProtocolError("the params of a cloud sample are not an object");
            CloudSampleParams out;
            const json &shift = required(params, "shift");
            if (!shift.is_array() || shift.size() != 3)
                throw ProtocolError("'shift' is not an array of 3 numbers");
            for (size_t i = 0; i < 3; ++i)
            {
                if (!shift[i].is_number())
                    throw ProtocolError("'shift' holds a value that is not a number");
                out.shift[i] = shift[i].get<double>();
            }
            const json &limit = required(params, "limit");
            if (!limit.is_number_integer() || (!limit.is_number_unsigned() && limit.get<int64_t>() < 0))
                throw ProtocolError("'limit' is not a count");
            out.limit = static_cast<size_t>(limit.get<uint64_t>());
            return out;
        }

        json toJson(const ThumbnailParams &params)
        {
            json result = {{"size", params.size}};
            if (params.vis)
            {
                json vis = json::object();
                for (const auto &m : kVisMembers)
                {
                    const std::string &value = (*params.vis).*(m.field);
                    if (!value.empty())
                        vis[m.name] = value;
                }
                if ((*params.vis).nodata)
                    vis["nodata"] = *(*params.vis).nodata;
                result["vis"] = vis;
            }
            if (params.thermalTags)
                result["thermalTags"] = true;
            return result;
        }

        ThumbnailParams thumbnailParamsFromJson(const json &params)
        {
            if (!params.is_object())
                throw ProtocolError("the thumbnail params are not an object");
            ThumbnailParams result;
            const json &size = required(params, "size");
            if (!size.is_number_integer())
                throw ProtocolError("'size' is not an integer");
            result.size = size.get<int>();
            if (const json *vis = member(params, "vis"))
            {
                if (!vis->is_object())
                    throw ProtocolError("'vis' is not an object");
                ThumbVisParams parsed;
                for (const auto &m : kVisMembers)
                {
                    if (const json *value = member(*vis, m.name))
                    {
                        if (!value->is_string())
                            throw ProtocolError(std::string("'") + m.name + "' is not a string");
                        parsed.*(m.field) = value->get<std::string>();
                    }
                }
                if (const json *nodata = member(*vis, "nodata"))
                {
                    if (!nodata->is_number() || !std::isfinite(nodata->get<double>()))
                        throw ProtocolError("'nodata' is not a finite number");
                    parsed.nodata = nodata->get<double>();
                }
                result.vis = parsed;
            }
            result.thermalTags = optionalBool(params, "thermalTags", false);
            return result;
        }

        // ---- builds

        std::string encodeProgress(double fraction)
        {
            if (!(fraction > 0.0))
                fraction = 0.0;
            else if (fraction > 1.0)
                fraction = 1.0;
            return json{{"progress", fraction}}.dump();
        }

        std::optional<double> decodeProgress(std::string_view line)
        {
            if (line.empty() || line.front() != '{' || nestsTooDeep(line))
                return std::nullopt;
            const json parsed = json::parse(line.begin(), line.end(), nullptr, false);
            if (!parsed.is_object())
                return std::nullopt;
            const json *progress = member(parsed, "progress");
            if (progress == nullptr || !progress->is_number())
                return std::nullopt;
            return progress->get<double>();
        }

        std::optional<int> buildThreadsFromJson(const json &params)
        {
            const json *threads = params.is_object() ? member(params, "threads") : nullptr;
            if (threads == nullptr)
                return std::nullopt;
            if (!threads->is_number_integer() || threads->get<int64_t>() < 1 || threads->get<int64_t>() > 4096)
                throw ProtocolError("'threads' is not an integer from 1 to 4096");
            return threads->get<int>();
        }

        namespace
        {
            void setBuildThreads(json &result, const std::optional<int> &threads)
            {
                if (threads)
                    result["threads"] = *threads;
            }

            // The members of a photo's georeference: width, height and the four corners of footprint
            json photoToJson(const PhotoGeoreference &photo)
        {
            json footprint = json::array();
            for (const auto &corner : photo.footprint)
                footprint.push_back(json::array({corner[0], corner[1]}));
            return {{"width", photo.width}, {"height", photo.height}, {"footprint", footprint}};
        }

        // @throws ProtocolError for a size that is not an integer from 1 to 1000000, a footprint
        // that is not four [longitude, latitude] of finite numbers
        void readPhoto(const json &params, PhotoGeoreference &photo)
        {
            for (const char *name : {"width", "height"})
            {
                const json &size = required(params, name);
                if (!size.is_number_integer() || size.get<int64_t>() < 1 || size.get<int64_t>() > 1'000'000)
                    throw ProtocolError(std::string("'") + name + "' is not an integer from 1 to 1000000");
            }
            photo.width = required(params, "width").get<int>();
            photo.height = required(params, "height").get<int>();

            const json &footprint = required(params, "footprint");
            if (!footprint.is_array() || footprint.size() != photo.footprint.size())
                throw ProtocolError("'footprint' is not an array of four corners");
            for (size_t i = 0; i < photo.footprint.size(); i++)
            {
                const json &corner = footprint[i];
                if (!corner.is_array() || corner.size() != 2 || !corner[0].is_number() || !corner[1].is_number())
                    throw ProtocolError("a corner of 'footprint' is not [longitude, latitude]");
                for (size_t axis = 0; axis < 2; axis++)
                {
                    const double value = corner[axis].get<double>();
                    if (!std::isfinite(value))
                        throw ProtocolError("a corner of 'footprint' is not a finite number");
                    photo.footprint[i][axis] = value;
                }
            }
        }
        } // namespace

        json toJson(const CogParams &params)
        {
            json result = json::object();
            setBuildThreads(result, params.threads);
            if (params.photo)
                result["photo"] = photoToJson(*params.photo);
            if (params.sourceStatistics)
                result["sourceStatistics"] = true;
            return result;
        }

        CogParams cogParamsFromJson(const json &params)
        {
            if (!params.is_object())
                throw ProtocolError("the cog params are not an object");
            CogParams result;
            result.threads = buildThreadsFromJson(params);
            if (const json *photo = member(params, "photo"))
            {
                if (!photo->is_object())
                    throw ProtocolError("'photo' is not an object");
                result.photo = PhotoGeoreference{};
                readPhoto(*photo, *result.photo);
            }
            result.sourceStatistics = optionalBool(params, "sourceStatistics", false);
            return result;
        }

        namespace
        {
            // The `inputs` of params: a path each, as an object of its own (`path`, or `path64` for
            // one that is no UTF-8); none when there are none
            void setInputs(json &params, const std::vector<fs::path> &paths)
            {
                json inputs = json::array();
                for (const fs::path &input : paths)
                {
                    json item = json::object();
                    setText(item, "path", io::toUtf8(input));
                    inputs.push_back(std::move(item));
                }
                if (!inputs.empty())
                    params["inputs"] = std::move(inputs);
            }

            std::vector<fs::path> getInputs(const json &params)
            {
                std::vector<fs::path> result;
                const json *inputs = member(params, "inputs");
                if (inputs == nullptr)
                    return result;
                if (!inputs->is_array())
                    throw ProtocolError("'inputs' is not an array");
                for (const json &item : *inputs)
                {
                    if (!item.is_object())
                        throw ProtocolError("an item of 'inputs' is not an object");
                    fs::path input = getPath(item, "path");
                    if (input.empty())
                        throw ProtocolError("an item of 'inputs' has no path");
                    result.push_back(std::move(input));
                }
                return result;
            }

            int positiveInt(const json &object, const char *name)
            {
                const json &value = required(object, name);
                if (!value.is_number_integer() || value.get<int64_t>() < 1 ||
                    value.get<int64_t>() > std::numeric_limits<int>::max())
                    throw ProtocolError(std::string("'") + name + "' is not a positive integer");
                return value.get<int>();
            }

            const json &arrayOf(const json &result, const char *name, size_t count)
            {
                if (!result.is_object())
                    throw ProtocolError("the result is not an object");
                const json &items = required(result, name);
                if (!items.is_array() || items.size() != count)
                    throw ProtocolError(std::string("'") + name + "' is not an array of " + std::to_string(count) + " items");
                return items;
            }
        } // namespace

        json toJson(const CopcParams &params)
        {
            json result = json::object();
            setInputs(result, params.inputs);
            setBuildThreads(result, params.threads);
            if (!params.targetCrs.empty())
                result["targetCrs"] = params.targetCrs;
            if (params.dropCrs)
                result["dropCrs"] = true;
            return result;
        }

        CopcParams copcParamsFromJson(const json &params)
        {
            if (!params.is_object())
                throw ProtocolError("the copc params are not an object");
            CopcParams result;
            result.inputs = getInputs(params);
            result.threads = buildThreadsFromJson(params);
            if (const json *target = member(params, "targetCrs"))
            {
                if (!target->is_string())
                    throw ProtocolError("'targetCrs' is not a string");
                result.targetCrs = target->get<std::string>();
            }
            if (const json *drop = member(params, "dropCrs"))
            {
                if (!drop->is_boolean())
                    throw ProtocolError("'dropCrs' is not a boolean");
                result.dropCrs = drop->get<bool>();
            }
            if (result.dropCrs && !result.targetCrs.empty())
                throw ProtocolError("'dropCrs' and 'targetCrs' cannot be set together");
            return result;
        }

        json toJson(const CopcResult &result)
        {
            json out = {{"transformed", result.transformed}, {"warnings", result.warnings}};
            if (result.maxNodePoints)
                out["maxNodePoints"] = *result.maxNodePoints;
            return out;
        }

        CopcResult copcResultFromJson(const json &result)
        {
            if (!result.is_object())
                throw ProtocolError("the copc result is not an object");
            CopcResult out;
            const json &transformed = required(result, "transformed");
            if (!transformed.is_boolean())
                throw ProtocolError("'transformed' is not a boolean");
            out.transformed = transformed.get<bool>();
            if (const json *points = member(result, "maxNodePoints"))
            {
                if (!points->is_number_unsigned())
                    throw ProtocolError("'maxNodePoints' is not a count");
                out.maxNodePoints = points->get<uint64_t>();
            }
            const json &warnings = required(result, "warnings");
            if (!warnings.is_array())
                throw ProtocolError("'warnings' is not an array");
            for (const auto &w : warnings)
            {
                if (!w.is_string())
                    throw ProtocolError("a warning is not a string");
                out.warnings.push_back(cutAtCharacter(w.get<std::string>(), kMaxMessageBytes));
            }
            return out;
        }

        json toJson(const RasterShapesParams &params)
        {
            json result = json::object();
            setInputs(result, params.inputs);
            if (params.xmp)
                result["xmp"] = true;
            return result;
        }

        RasterShapesParams rasterShapesParamsFromJson(const json &params)
        {
            if (!params.is_object())
                throw ProtocolError("the rasterShapes params are not an object");
            RasterShapesParams result;
            result.inputs = getInputs(params);
            result.xmp = optionalBool(params, "xmp", false);
            return result;
        }

        json toJson(const std::vector<RasterShape> &shapes)
        {
            json items = json::array();
            for (const RasterShape &shape : shapes)
            {
                if (!shape.error.empty())
                {
                    items.push_back({{"error", shape.error}});
                    continue;
                }
                json item = {{"width", shape.width}, {"height", shape.height}, {"bands", shape.bands}, {"type", shape.type}};
                if (shape.geoTransform)
                    item["geoTransform"] = *shape.geoTransform;
                // The CRS is text of the file (a WKT), which goes as base64 when it is no UTF-8
                setText(item, "wkt", shape.wkt);
                json descriptions = json::array();
                for (const std::string &description : shape.descriptions)
                {
                    json band = json::object();
                    setText(band, "description", description);
                    descriptions.push_back(std::move(band));
                }
                item["descriptions"] = std::move(descriptions);
                if (!shape.xmp.empty())
                    setText(item, "xmp", shape.xmp);
                items.push_back(std::move(item));
            }
            return {{"shapes", std::move(items)}};
        }

        std::vector<RasterShape> rasterShapesFromJson(const json &result, size_t count)
        {
            std::vector<RasterShape> shapes;
            for (const json &item : arrayOf(result, "shapes", count))
            {
                if (!item.is_object())
                    throw ProtocolError("a shape is not an object");
                RasterShape shape;
                if (member(item, "error") != nullptr)
                    shape.error = requiredString(item, "error");
                else
                {
                    shape.width = positiveInt(item, "width");
                    shape.height = positiveInt(item, "height");
                    shape.bands = positiveInt(item, "bands");
                    shape.type = requiredString(item, "type");
                    if (const json *gt = member(item, "geoTransform"))
                    {
                        if (!gt->is_array() || gt->size() != 6)
                            throw ProtocolError("'geoTransform' is not an array of 6 numbers");
                        std::array<double, 6> values{};
                        for (size_t i = 0; i < 6; ++i)
                        {
                            if (!(*gt)[i].is_number())
                                throw ProtocolError("'geoTransform' holds a value that is not a number");
                            values[i] = (*gt)[i].get<double>();
                        }
                        shape.geoTransform = values;
                    }
                    shape.wkt = getText(item, "wkt").value_or("");
                    const json &descriptions = required(item, "descriptions");
                    if (!descriptions.is_array() || descriptions.size() != static_cast<size_t>(shape.bands))
                        throw ProtocolError("'descriptions' is not an array of a description per band");
                    for (const json &band : descriptions)
                    {
                        if (!band.is_object())
                            throw ProtocolError("a description is not an object");
                        shape.descriptions.push_back(getText(band, "description").value_or(""));
                    }
                    shape.xmp = getText(item, "xmp").value_or("");
                }
                shapes.push_back(std::move(shape));
            }
            return shapes;
        }

        const char *toString(Georeference georeference)
        {
            switch (georeference)
            {
            case Georeference::GeoTransform:
                return "geotransform";
            case Georeference::Gcps:
                return "gcps";
            case Georeference::None:
                break;
            }
            return "none";
        }

        json toJson(const CrsProbeParams &params)
        {
            json result = json::object();
            setInputs(result, params.inputs);
            if (!params.crs.empty())
                result["crs"] = params.crs;
            if (params.traces)
                result["traces"] = true;
            if (params.companions)
                result["companions"] = true;
            if (params.candidates)
                result["candidates"] = true;
            return result;
        }

        CrsProbeParams crsProbeParamsFromJson(const json &params)
        {
            if (!params.is_object())
                throw ProtocolError("the crsProbe params are not an object");
            CrsProbeParams result;
            result.inputs = getInputs(params);
            if (const json *crs = member(params, "crs"))
            {
                if (!crs->is_array())
                    throw ProtocolError("'crs' is not an array");
                for (const json &item : *crs)
                {
                    if (!item.is_string())
                        throw ProtocolError("an item of 'crs' is not a string");
                    result.crs.push_back(item.get<std::string>());
                }
            }
            result.traces = optionalBool(params, "traces", false);
            result.companions = optionalBool(params, "companions", false);
            result.candidates = optionalBool(params, "candidates", false);
            return result;
        }

        namespace
        {
            json lonLatJson(const std::array<double, 2> &position)
            {
                return json::array({position[0], position[1]});
            }

            std::array<double, 2> lonLatFromJson(const json &position)
            {
                if (!position.is_array() || position.size() != 2 || !position[0].is_number() ||
                    !position[1].is_number())
                    throw ProtocolError("a position is not [longitude, latitude]");
                const std::array<double, 2> result{position[0].get<double>(), position[1].get<double>()};
                if (!std::isfinite(result[0]) || !std::isfinite(result[1]) || result[1] < -90.0 || result[1] > 90.0)
                    throw ProtocolError("a position is not a longitude and a latitude");
                return result;
            }

            // The footprint of a placeable raster: the closed ring of its corners
            constexpr size_t kFootprintPoints = 5;

            json toJson(const CrsPlacement &placement)
            {
                if (!placement.placeable)
                    return {{"placeable", false}, {"footprint", nullptr}, {"center", nullptr}};
                json ring = json::array();
                for (const auto &position : placement.footprint)
                    ring.push_back(lonLatJson(position));
                return {{"placeable", true}, {"footprint", std::move(ring)}, {"center", lonLatJson(placement.center)}};
            }

            CrsPlacement crsPlacementFromJson(const json &item)
            {
                if (!item.is_object())
                    throw ProtocolError("a placement is not an object");
                const json &placeable = required(item, "placeable");
                if (!placeable.is_boolean())
                    throw ProtocolError("'placeable' is not a boolean");
                CrsPlacement placement;
                placement.placeable = placeable.get<bool>();
                if (!placement.placeable)
                    return placement;
                const json &ring = required(item, "footprint");
                if (!ring.is_array() || ring.size() != kFootprintPoints)
                    throw ProtocolError("'footprint' is not a ring of " + std::to_string(kFootprintPoints) + " positions");
                for (const json &position : ring)
                    placement.footprint.push_back(lonLatFromJson(position));
                placement.center = lonLatFromJson(required(item, "center"));
                return placement;
            }

            std::optional<Georeference> parseGeoreference(std::string_view name)
            {
                for (const Georeference value : {Georeference::None, Georeference::GeoTransform, Georeference::Gcps})
                    if (name == toString(value))
                        return value;
                return std::nullopt;
            }
        } // namespace

        json toJson(const std::vector<CrsProbeFile> &files, const CrsProbeParams &params)
        {
            json items = json::array();
            for (const CrsProbeFile &file : files)
            {
                if (!file.error.empty())
                {
                    items.push_back({{"error", file.error}});
                    continue;
                }
                json item = {{"georef", toString(file.georef)}, {"cogLayout", file.cogLayout}};
                setText(item, "wkt", file.wkt);
                json at = json::array();
                for (const CrsPlacement &placement : file.at)
                    at.push_back(toJson(placement));
                item["at"] = std::move(at);
                // The members of what was asked for are there, even when empty
                if (params.traces)
                    item["traces"] = file.traces;
                if (params.companions)
                {
                    json companions = json::array();
                    for (const CrsCompanion &companion : file.companions)
                    {
                        json entry = {{"file", companion.file}};
                        setText(entry, "text", companion.text);
                        companions.push_back(std::move(entry));
                    }
                    item["companions"] = std::move(companions);
                }
                if (params.candidates)
                {
                    json candidates = json::array();
                    for (const CrsCandidate &candidate : file.candidates)
                    {
                        json entry = {{"source", candidate.source}, {"wkt", candidate.wkt}, {"at", toJson(candidate.at)}};
                        setText(entry, "evidence", candidate.evidence);
                        candidates.push_back(std::move(entry));
                    }
                    item["candidates"] = std::move(candidates);
                }
                items.push_back(std::move(item));
            }
            return {{"files", std::move(items)}};
        }

        std::vector<CrsProbeFile> crsProbeFromJson(const json &result, size_t count, size_t crsCount)
        {
            std::vector<CrsProbeFile> files;
            for (const json &item : arrayOf(result, "files", count))
            {
                if (!item.is_object())
                    throw ProtocolError("a file is not an object");
                CrsProbeFile file;
                if (member(item, "error") != nullptr)
                    file.error = requiredString(item, "error");
                else
                {
                    file.wkt = getText(item, "wkt").value_or("");
                    const auto georef = parseGeoreference(requiredString(item, "georef"));
                    if (!georef)
                        throw ProtocolError("'georef' is not a georeference");
                    file.georef = *georef;
                    const json &cogLayout = required(item, "cogLayout");
                    if (!cogLayout.is_boolean())
                        throw ProtocolError("'cogLayout' is not a boolean");
                    file.cogLayout = cogLayout.get<bool>();
                    const json &at = required(item, "at");
                    if (!at.is_array() || at.size() != crsCount)
                        throw ProtocolError("'at' is not an array of a placement per coordinate system");
                    for (const json &placement : at)
                        file.at.push_back(crsPlacementFromJson(placement));
                    if (const json *traces = member(item, "traces"))
                    {
                        if (!traces->is_array())
                            throw ProtocolError("'traces' is not an array");
                        for (const json &trace : *traces)
                        {
                            if (!trace.is_string())
                                throw ProtocolError("a trace is not a string");
                            file.traces.push_back(trace.get<std::string>());
                        }
                    }
                    if (const json *companions = member(item, "companions"))
                    {
                        if (!companions->is_array())
                            throw ProtocolError("'companions' is not an array");
                        for (const json &companion : *companions)
                        {
                            if (!companion.is_object())
                                throw ProtocolError("a companion is not an object");
                            const std::string name = requiredString(companion, "file");
                            // The host reads it in the folder of the raster: a name never leads out of it
                            if (name.empty() || name.find_first_of("/\\") != std::string::npos || name == "..")
                                throw ProtocolError("'" + name + "' is not the name of a file");
                            file.companions.push_back({name, getText(companion, "text").value_or("")});
                        }
                    }
                    if (const json *candidates = member(item, "candidates"))
                    {
                        if (!candidates->is_array())
                            throw ProtocolError("'candidates' is not an array");
                        for (const json &candidate : *candidates)
                        {
                            if (!candidate.is_object())
                                throw ProtocolError("a candidate is not an object");
                            CrsCandidate parsed;
                            parsed.source = requiredString(candidate, "source");
                            if (parsed.source != kCandidateFileTrace && parsed.source != kCandidateCompanion)
                                throw ProtocolError("'" + parsed.source + "' is not the source of a candidate");
                            parsed.evidence = getText(candidate, "evidence").value_or("");
                            parsed.wkt = requiredString(candidate, "wkt");
                            parsed.at = crsPlacementFromJson(required(candidate, "at"));
                            file.candidates.push_back(std::move(parsed));
                        }
                    }
                }
                files.push_back(std::move(file));
            }
            return files;
        }

        json toJson(const SetCrsParams &params)
        {
            json result = json::object();
            setText(result, "crs", params.crs);
            return result;
        }

        SetCrsParams setCrsParamsFromJson(const json &params)
        {
            if (!params.is_object())
                throw ProtocolError("the setCrs params are not an object");
            SetCrsParams result;
            result.crs = getText(params, "crs").value_or("");
            if (result.crs.empty())
                throw ProtocolError("'crs' is missing");
            return result;
        }

        json toJson(const SetCrsResult &result)
        {
            json item = {{"changed", result.changed}};
            if (!result.previous.empty())
                setText(item, "previous", result.previous);
            if (!result.current.empty())
                setText(item, "current", result.current);
            return item;
        }

        SetCrsResult setCrsResultFromJson(const json &result)
        {
            if (!result.is_object())
                throw ProtocolError("the setCrs result is not an object");
            SetCrsResult parsed;
            const json &changed = required(result, "changed");
            if (!changed.is_boolean())
                throw ProtocolError("'changed' is not a boolean");
            parsed.changed = changed.get<bool>();
            parsed.previous = getText(result, "previous").value_or("");
            parsed.current = getText(result, "current").value_or("");
            return parsed;
        }

        json toJson(const ResizeImagesParams &params)
        {
            json images = json::array();
            for (const auto &image : params.images)
            {
                json item = {{"name", image.name}, {"width", image.width}, {"height", image.height}};
                setText(item, "source", io::toUtf8(image.source));
                images.push_back(std::move(item));
            }
            json result = {{"images", std::move(images)}, {"quality", params.quality}};
            setBuildThreads(result, params.threads);
            return result;
        }

        ResizeImagesParams resizeImagesParamsFromJson(const json &params)
        {
            if (!params.is_object())
                throw ProtocolError("the resizeImages params are not an object");
            ResizeImagesParams result;
            const json &images = required(params, "images");
            if (!images.is_array())
                throw ProtocolError("'images' is not an array");
            for (const json &item : images)
            {
                if (!item.is_object())
                    throw ProtocolError("an image is not an object");
                ResizeImagesParams::Image image;
                image.source = getPath(item, "source");
                if (image.source.empty())
                    throw ProtocolError("an image has no source");
                image.name = requiredString(item, "name");
                // A file of the folder `out`, nothing else
                const fs::path name = io::fromUtf8(image.name);
                if (image.name.empty() || name != name.filename() || image.name == "." || image.name == "..")
                    throw ProtocolError("'" + image.name + "' is not the name of a file");
                image.width = positiveInt(item, "width");
                image.height = positiveInt(item, "height");
                result.images.push_back(std::move(image));
            }
            if (const json *quality = member(params, "quality"))
            {
                if (!quality->is_number_integer() || quality->get<int64_t>() < 1 || quality->get<int64_t>() > 100)
                    throw ProtocolError("'quality' is not an integer from 1 to 100");
                result.quality = quality->get<int>();
            }
            result.threads = buildThreadsFromJson(params);
            return result;
        }

        json resizeResultsToJson(const std::vector<std::string> &errors)
        {
            return {{"errors", errors}};
        }

        std::vector<std::string> resizeResultsFromJson(const json &result, size_t count)
        {
            std::vector<std::string> errors;
            for (const json &item : arrayOf(result, "errors", count))
            {
                if (!item.is_string())
                    throw ProtocolError("an error is not a string");
                errors.push_back(item.get<std::string>());
            }
            return errors;
        }

        namespace
        {
            json intArray(const std::vector<int> &values) { return values; }

            std::vector<int> getInts(const json &object, const char *name)
            {
                const json &values = required(object, name);
                if (!values.is_array())
                    throw ProtocolError(std::string("'") + name + "' is not an array");
                std::vector<int> result;
                for (const json &v : values)
                {
                    if (!v.is_number_integer() || v.get<int64_t>() < std::numeric_limits<int>::min() ||
                        v.get<int64_t>() > std::numeric_limits<int>::max())
                        throw ProtocolError(std::string("'") + name + "' holds a value that is not an integer");
                    result.push_back(v.get<int>());
                }
                return result;
            }

            int getInt(const json &object, const char *name)
            {
                const json &value = required(object, name);
                if (!value.is_number_integer() || value.get<int64_t>() < std::numeric_limits<int>::min() ||
                    value.get<int64_t>() > std::numeric_limits<int>::max())
                    throw ProtocolError(std::string("'") + name + "' is not an integer");
                return value.get<int>();
            }
        } // namespace

        json toJson(const MergeBandsParams &params)
        {
            json result = json::object();
            setInputs(result, params.inputs);
            if (params.crop)
            {
                const AlignmentCrop &c = *params.crop;
                result["crop"] = {{"dx", intArray(c.dx)},       {"dy", intArray(c.dy)},       {"padLeft", c.padLeft},
                                  {"padRight", c.padRight},     {"padTop", c.padTop},         {"padBottom", c.padBottom},
                                  {"outW", c.outW},             {"outH", c.outH}};
            }
            json names = json::array();
            for (const std::string &name : params.names)
            {
                json band = json::object();
                setText(band, "name", name);
                names.push_back(std::move(band));
            }
            result["names"] = std::move(names);
            setText(result, "xmp", params.xmp);
            setBuildThreads(result, params.threads);
            return result;
        }

        MergeBandsParams mergeBandsParamsFromJson(const json &params)
        {
            if (!params.is_object())
                throw ProtocolError("the mergeBands params are not an object");
            MergeBandsParams result;
            result.inputs = getInputs(params);
            if (result.inputs.size() < 2)
                throw ProtocolError("a merge has at least 2 inputs");
            if (const json *crop = member(params, "crop"))
            {
                if (!crop->is_object())
                    throw ProtocolError("'crop' is not an object");
                AlignmentCrop c;
                c.dx = getInts(*crop, "dx");
                c.dy = getInts(*crop, "dy");
                if (c.dx.size() != result.inputs.size() || c.dy.size() != result.inputs.size())
                    throw ProtocolError("the crop has not a shift per input");
                c.padLeft = getInt(*crop, "padLeft");
                c.padRight = getInt(*crop, "padRight");
                c.padTop = getInt(*crop, "padTop");
                c.padBottom = getInt(*crop, "padBottom");
                c.outW = positiveInt(*crop, "outW");
                c.outH = positiveInt(*crop, "outH");
                result.crop = std::move(c);
            }
            const json &names = required(params, "names");
            if (!names.is_array())
                throw ProtocolError("'names' is not an array");
            for (const json &band : names)
            {
                if (!band.is_object())
                    throw ProtocolError("a name is not an object");
                result.names.push_back(getText(band, "name").value_or(""));
            }
            result.xmp = getText(params, "xmp").value_or("");
            result.threads = buildThreadsFromJson(params);
            return result;
        }

        json toJson(const MergePreviewParams &params)
        {
            json result = {{"bands", intArray(params.bands)}, {"size", params.size}};
            setInputs(result, params.inputs);
            return result;
        }

        MergePreviewParams mergePreviewParamsFromJson(const json &params)
        {
            if (!params.is_object())
                throw ProtocolError("the mergePreview params are not an object");
            MergePreviewParams result;
            result.inputs = getInputs(params);
            if (result.inputs.empty())
                throw ProtocolError("a preview has inputs");
            result.bands = getInts(params, "bands");
            if (result.bands.size() < 3)
                throw ProtocolError("a preview has at least 3 bands");
            for (const int band : result.bands)
                if (band < 1)
                    throw ProtocolError("'bands' holds a band that is not 1-based");
            result.size = positiveInt(params, "size");
            return result;
        }

        json toJson(const AlignParams &params)
        {
            json result = {{"options", params.options}};
            setText(result, "reference", io::toUtf8(params.reference));
            return result;
        }

        AlignParams alignParamsFromJson(const json &params)
        {
            if (!params.is_object())
                throw ProtocolError("the align params are not an object");
            AlignParams result;
            result.reference = getPath(params, "reference");
            if (result.reference.empty())
                throw ProtocolError("'reference' is missing");
            if (const json *options = member(params, "options"))
            {
                if (!options->is_object())
                    throw ProtocolError("'options' is not an object");
                result.options = *options;
            }
            return result;
        }

        json toJson(const ConvertedModelFiles &files)
        {
            json result = json::object();
            setText(result, "obj", files.obj);
            if (!files.mtl.empty())
                setText(result, "mtl", files.mtl);
            return result;
        }

        ConvertedModelFiles convertedModelFromJson(const json &result)
        {
            ConvertedModelFiles files;
            files.obj = getText(result, "obj").value_or("");
            files.mtl = getText(result, "mtl").value_or("");
            if (files.obj.empty())
                throw ProtocolError("'obj' is missing");
            // The host opens them in the folder it made: a name never leads out of it
            for (const std::string &name : {files.obj, files.mtl})
                if (name.find_first_of("/\\") != std::string::npos || name == "..")
                    throw ProtocolError("'" + name + "' is not the name of a file");
            return files;
        }

        std::vector<fs::path> helperOperationInputs(const Request &request)
        {
            if (request.op == op::kAlign || request.op == op::kAlignValidation)
                return {alignParamsFromJson(request.params).reference};
            if (request.op == op::kMergeBands)
                return mergeBandsParamsFromJson(request.params).inputs;
            if (request.op == op::kMergePreview)
                return mergePreviewParamsFromJson(request.params).inputs;
            if (request.op == op::kRasterShapes)
                return rasterShapesParamsFromJson(request.params).inputs;
            if (request.op == op::kCrsProbe)
                return crsProbeParamsFromJson(request.params).inputs;
            std::vector<fs::path> inputs;
            if (request.op == op::kResizeImages)
                for (const auto &image : resizeImagesParamsFromJson(request.params).images)
                    inputs.push_back(image.source);
            return inputs;
        }

        json toJson(const VectorParams &params)
        {
            json result = json::object();
            if (!params.source.empty())
                setText(result, "source", io::toUtf8(params.source));
            setBuildThreads(result, params.threads);
            return result;
        }

        VectorParams vectorParamsFromJson(const json &params)
        {
            if (!params.is_object())
                throw ProtocolError("the vector params are not an object");
            VectorParams result;
            result.source = getPath(params, "source");
            result.threads = buildThreadsFromJson(params);
            return result;
        }

        json toJson(const GeoprojectParams &params)
        {
            json result = photoToJson(params);
            if (!params.outsize.empty())
                result["outsize"] = params.outsize;
            return result;
        }

        GeoprojectParams geoprojectParamsFromJson(const json &params)
        {
            if (!params.is_object())
                throw ProtocolError("the geoproject params are not an object");
            GeoprojectParams result;
            readPhoto(params, result);
            if (const json *outsize = member(params, "outsize"))
            {
                if (!outsize->is_string())
                    throw ProtocolError("'outsize' is not a string");
                result.outsize = outsize->get<std::string>();
            }
            return result;
        }

        json toJson(const MaskParams &params)
        {
            json result = {{"nearDist", params.nearDist}, {"white", params.white}};
            if (!params.color.empty())
                result["color"] = params.color;
            setBuildThreads(result, params.threads);
            return result;
        }

        MaskParams maskParamsFromJson(const json &params)
        {
            if (!params.is_object())
                throw ProtocolError("the mask params are not an object");
            MaskParams result;
            if (const json *near = member(params, "nearDist"))
            {
                if (!near->is_number_integer() || near->get<int64_t>() < std::numeric_limits<int>::min() ||
                    near->get<int64_t>() > std::numeric_limits<int>::max())
                    throw ProtocolError("'nearDist' is not an integer");
                result.nearDist = near->get<int>();
            }
            result.white = optionalBool(params, "white", false);
            if (const json *color = member(params, "color"))
            {
                if (!color->is_string())
                    throw ProtocolError("'color' is not a string");
                result.color = color->get<std::string>();
            }
            result.threads = buildThreadsFromJson(params);
            return result;
        }

        json toJson(const StatisticsParams &params)
        {
            json result = json::object();
            if (params.nodata)
                result["nodata"] = *params.nodata;
            setBuildThreads(result, params.threads);
            return result;
        }

        StatisticsParams statisticsParamsFromJson(const json &params)
        {
            if (!params.is_object())
                throw ProtocolError("the statistics params are not an object");
            StatisticsParams result;
            if (const json *nodata = member(params, "nodata"))
            {
                if (!nodata->is_number() || !std::isfinite(nodata->get<double>()))
                    throw ProtocolError("'nodata' is not a finite number");
                result.nodata = nodata->get<double>();
            }
            result.threads = buildThreadsFromJson(params);
            return result;
        }

        json toJson(const ValidateParams &params)
        {
            json result = json::object();
            setBuildThreads(result, params.threads);
            return result;
        }

        ValidateParams validateParamsFromJson(const json &params)
        {
            if (!params.is_object())
                throw ProtocolError("the validate params are not an object");
            return ValidateParams{buildThreadsFromJson(params)};
        }

        json toJson(const TrackParams &params)
        {
            json result = {{"source", params.source}, {"maxRateHz", params.maxRateHz}};
            if (!params.sidecar.empty())
                setText(result, "sidecar", io::toUtf8(params.sidecar));
            return result;
        }

        TrackParams trackParamsFromJson(const json &params)
        {
            if (!params.is_object())
                throw ProtocolError("the track params are not an object");
            TrackParams result;
            result.source = requiredString(params, "source");
            result.sidecar = getPath(params, "sidecar");
            result.maxRateHz = requiredNumber(params, "maxRateHz");
            if (!(result.maxRateHz > 0))
                throw ProtocolError("'maxRateHz' is not positive");
            return result;
        }

        json toJson(const TrackResult &result)
        {
            return {{"samples", result.samples}, {"gateDropped", result.gateDropped}, {"damaged", result.damaged}};
        }

        TrackResult trackResultFromJson(const json &result)
        {
            if (!result.is_object())
                throw ProtocolError("the track result is not an object");
            return {optionalCount(result, "samples", 0), optionalCount(result, "gateDropped", 0),
                    optionalCount(result, "damaged", 0)};
        }

        json toJson(const PhotoTileParams &params)
        {
            json result = photoToJson(params);
            result["z"] = params.z;
            result["x"] = params.x;
            result["y"] = params.y;
            if (params.tms)
                result["tms"] = true;
            result["tileSize"] = params.tileSize;
            result["format"] = imageFormatExtension(params.format);
            return result;
        }

        PhotoTileParams photoTileParamsFromJson(const json &params)
        {
            if (!params.is_object())
                throw ProtocolError("the photoTile params are not an object");
            PhotoTileParams result;
            readPhoto(params, result);

            // An integer member from `min` to `max`
            const auto integer = [&params](const char *name, int64_t min, int64_t max) {
                const json &value = required(params, name);
                if (!value.is_number_integer() || value.get<int64_t>() < min || value.get<int64_t>() > max)
                    throw ProtocolError(std::string("'") + name + "' is not an integer from " + std::to_string(min) +
                                        " to " + std::to_string(max));
                return static_cast<int>(value.get<int64_t>());
            };
            result.z = integer("z", 0, 30);
            const int64_t last = (int64_t{1} << result.z) - 1;
            result.x = integer("x", 0, last);
            result.y = integer("y", 0, last);
            result.tms = optionalBool(params, "tms", false);
            result.tileSize = integer("tileSize", 1, 4096);
            if ((result.tileSize & (result.tileSize - 1)) != 0)
                throw ProtocolError("'tileSize' is not a power of two");

            const json &format = required(params, "format");
            if (!format.is_string())
                throw ProtocolError("'format' is not a string");
            const std::string name = format.get<std::string>();
            bool known = false;
            for (const ImageFormat candidate : {ImageFormat::Png, ImageFormat::Jpeg, ImageFormat::Webp})
                if (name == imageFormatExtension(candidate))
                {
                    result.format = candidate;
                    known = true;
                }
            if (!known)
                throw ProtocolError("'format' is not \"png\", \"jpg\" or \"webp\"");
            return result;
        }

    } // namespace raster
} // namespace ddb
