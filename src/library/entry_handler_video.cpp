/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// Video and GeoVideo entries. A video is read in the raster helper (raster_helper.h): its
// properties, the picture it keeps of itself and its flight data, which makes it a GeoVideo. The
// flight data of a GeoVideo is built into a GeoJSON track.

#include <string>
#include <vector>

#include "build_layout.h"
#include "entry.h"
#include "entry_handlers_builtin.h"
#include "json.h"
#include "logger.h"
#include "mio.h"
#include "raster_artefacts.h"
#include "raster_helper.h"
#include "video_metadata.h"

namespace ddb {

namespace {

// The subtitle file of the video as the helper is told about it: an absolute path, or none. The
// host decides, since it knows which file the index ignores on this thread.
fs::path srtPathOf(const fs::path &video) {
    const auto srt = srtSidecarOf(video);
    return srt ? fs::absolute(*srt).lexically_normal() : fs::path();
}

// Detection and the metadata step ask the same question: one probe of the helper serves both
const raster::ProbeOutcome &probeVideo(const fs::path &path, FingerprintContext &ctx) {
    raster::ProbeParams params;
    params.kind = raster::ProbeKind::Video;
    params.sidecarDecided = true;
    params.sidecar = srtPathOf(path);
    return raster::probeFile(ctx, path, params);
}

// The `telemetry` property of an entry: the source of its flight data, "" for none
std::string telemetryOf(const json &properties) {
    if (!properties.is_object())
        return {};
    const auto telemetry = properties.find("telemetry");
    return telemetry != properties.end() && telemetry->is_string() ? telemetry->get<std::string>() : std::string();
}

void warnNotRead(Entry &entry, const std::string &reason) {
    setEntryWarning(entry, "video not read: " + reason, warning_code::VideoNotRead);
}

// The position and the camera of the first fix of the flight data
void applyFix(const raster::VideoProbe &video, Entry &entry) {
    const TelemetrySample &fix = *video.fix;
    entry.point_geom.addPoint(fix.lon, fix.lat, fix.altitude().value_or(0.0));
    entry.properties["telemetry"] = video.telemetry;
    if (fix.altitudeKind)
        entry.properties["altitudeKind"] = altitudeKindName(*fix.altitudeKind);
    if (fix.relAlt)
        entry.properties["relativeAltitude"] = *fix.relAlt;

    // The camera points where its gimbal does; a heading the gimbal does not give is the drone's
    const auto yaw = fix.gimbal.yaw ? fix.gimbal.yaw : fix.drone.yaw;
    if (yaw)
        entry.properties["cameraYaw"] = *yaw;
    if (fix.gimbal.pitch)
        entry.properties["cameraPitch"] = *fix.gimbal.pitch;
    if (fix.gimbal.roll)
        entry.properties["cameraRoll"] = *fix.gimbal.roll;
    entry.properties["hasCameraOrientation"] = yaw && fix.gimbal.pitch && fix.gimbal.roll;
}

void applyVideo(const raster::VideoProbe &video, const fs::path &path, Entry &entry) {
    if (video.width > 0 && video.height > 0) {
        entry.properties["width"] = video.width;
        entry.properties["height"] = video.height;
    }
    if (video.duration)
        entry.properties["duration"] = *video.duration;
    if (video.frameRate)
        entry.properties["frameRate"] = *video.frameRate;
    if (!video.videoCodec.empty())
        entry.properties["videoCodec"] = video.videoCodec;
    if (video.captureTime)
        entry.properties["captureTime"] = *video.captureTime;
    if (!video.make.empty())
        entry.properties["make"] = video.make;
    if (!video.model.empty())
        entry.properties["model"] = video.model;
    if (isThermalVideo(path, video.make, video.model))
        entry.properties["sensorCategory"] = "thermal";
    entry.properties["hasCover"] = video.hasCover;

    if (entry.type == EntryType::GeoVideo && video.fix)
        applyFix(video, entry);
    if (video.damaged > 0) {
        LOGW << video.damaged << " samples of the flight data of " << io::toUtf8(path) << " cannot be decoded";
    }

    if (!video.notRead.empty())
        warnNotRead(entry, video.notRead);
    else if (video.telemetryError)
        setEntryWarning(entry,
                        "telemetry not read: " + video.telemetryError->source + ": " + video.telemetryError->reason,
                        warning_code::VideoTelemetryUnreadable);
}

class VideoEntryHandler : public EntryHandler {
  public:
    VideoEntryHandler(EntryType type, std::string name) : EntryHandler(type, std::move(name)) {}

    // The Video handler claims the extensions: detection says which videos are GeoVideos
    std::vector<std::string> extensions() const override {
        return type() == EntryType::Video ? videoExtensions() : std::vector<std::string>{};
    }

    EntryType detect(const fs::path &path, FingerprintContext &ctx) const override {
        if (!isReadableVideo(path))
            return EntryType::Video;
        const raster::ProbeOutcome &outcome = probeVideo(path, ctx);
        return outcome.result && outcome.result->type == "GeoVideo" ? EntryType::GeoVideo : EntryType::Video;
    }

    void parseMetadata(const fs::path &path, Entry &entry, FingerprintContext &ctx) const override {
        // Every video says whether it has a thumbnail
        entry.properties["hasCover"] = false;
        if (!isReadableVideo(path))
            return;

        const raster::ProbeOutcome &outcome = probeVideo(path, ctx);
        if (outcome.result && outcome.result->video)
            applyVideo(*outcome.result->video, path, entry);
        else
            warnNotRead(entry, outcome.notRead.value_or(raster::videoFailureReason(raster::ErrorCode::Unreadable)));
    }

    // The name of a DJI video says whether it is the one of the thermal camera
    bool renameChangesMetadata(const Entry &e, const std::string &newPath) const override {
        if (!isReadableVideo(io::fromUtf8(e.path)) || !e.properties.is_object())
            return false;
        const std::string make = e.properties.value("make", std::string());
        const std::string model = e.properties.value("model", std::string());
        return isThermalVideo(io::fromUtf8(e.path), make, model) != isThermalVideo(io::fromUtf8(newPath), make, model);
    }

    std::string subfolder() const override {
        return type() == EntryType::GeoVideo ? VideoBuildSubfolder : std::string();
    }

    std::vector<std::string> buildPropertyKeys() const override {
        return type() == EntryType::GeoVideo ? std::vector<std::string>{"telemetry"} : std::vector<std::string>{};
    }

    // An entry with no source was indexed by a version that took the position of a video from
    // Exiv2: there is no track to make until it is parsed again
    bool isBuildable(const Entry &e) const override {
        return EntryHandler::isBuildable(e) && !telemetryOf(e.properties).empty();
    }

    // The subtitle file is the one source of flight data outside the video: a track made from it is
    // not the one of a copy of the same video that has no subtitle file
    json buildKeySource(const Entry &e) const override {
        if (telemetryOf(e.properties) != telemetry_source::kSrt)
            return nullptr;
        return {{"telemetry", telemetry_source::kSrt}};
    }

    std::vector<BuildArtifact> artifacts() const override {
        if (type() != EntryType::GeoVideo)
            return {};
        return {BuildArtifact::file("video.track", artifactPath(VideoBuildSubfolder, VideoTrackFileName),
                                    "application/geo+json", VideoTrackFileName)};
    }

    // The track of the source the entry names, and of no other one
    void build(const BuildContext &ctx) const override {
        raster::TrackParams params;
        params.source = telemetryOf(ctx.entry.properties);
        if (params.source == telemetry_source::kSrt)
            params.sidecar = srtPathOf(ctx.inputPath);

        // The helper writes only in a private folder made for it, as for every other build: on
        // Windows the confined process can write nowhere else. It goes with the scratch folder of
        // the build.
        const io::ScopedTempDir output = raster::makePrivateFolder(ctx.tempFolder, "out-");
        const fs::path produced = output.path() / VideoTrackFileName;
        try {
            const json result =
                raster::rasterHelper().buildTrack(ctx.inputPath, produced, raster::toJson(params), {});
            const raster::TrackResult track = raster::trackResultFromJson(result);
            if (track.damaged > 0) {
                LOGW << track.damaged << " samples of the flight data of " << ctx.entry.path << " cannot be decoded";
            }
        } catch (const raster::RasterNotReadException &e) {
            // What a reader that stopped printed can name paths of the server: the log has it
            throw raster::RasterNotReadException(
                e.code(), std::string("The flight track cannot be made: ") + raster::videoFailureReason(e.code()));
        }
        raster::publishArtefact(produced, ctx.tempFolder / VideoTrackFileName);
    }

    std::vector<SidecarRule> sidecarRules() const override { return {{{"mp4", "mov", "m4v"}, {"srt"}}}; }

    // A video has the picture it keeps of itself, when it keeps one
    ThumbnailSource thumbnailSource() const override { return ThumbnailSource::File; }

    bool hasThumbnail(const json &properties) const override {
        if (!properties.is_object())
            return false;
        const auto hasCover = properties.find("hasCover");
        return hasCover != properties.end() && hasCover->is_boolean() && hasCover->get<bool>();
    }

    bool hasThumbnail(const FingerprintContext &ctx) const override {
        return ctx.probe && ctx.probe->result && ctx.probe->result->video && ctx.probe->result->video->hasCover;
    }
};

}  // namespace

std::unique_ptr<EntryHandler> makeVideoEntryHandler(EntryType type) {
    return std::make_unique<VideoEntryHandler>(type, type == EntryType::Video ? "Video" : "GeoVideo");
}

}  // namespace ddb
