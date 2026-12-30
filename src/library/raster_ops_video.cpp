/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// The video operations of the raster helper (raster_ops.h): what a video says about itself and
// about its flight, and its flight track as a GeoJSON file.

#include <new>
#include <optional>
#include <string>
#include <system_error>

#include "exceptions.h"
#include "logger.h"
#include "mio.h"
#include "raster_ops.h"
#include "video_metadata.h"
#include "video_track.h"

namespace ddb {
namespace raster {

namespace {

std::optional<fs::path> sidecarOf(const fs::path &sidecar) {
    return sidecar.empty() ? std::nullopt : std::optional<fs::path>(sidecar);
}

}  // namespace

ProbeResult probeVideo(const fs::path &path, const ProbeParams &params) {
    ProbeResult result;
    result.type = "Video";
    VideoProbe video;
    try {
        const VideoInfo info = readVideoInfo(path);
        video.width = info.width;
        video.height = info.height;
        video.duration = info.duration;
        video.frameRate = info.frameRate;
        video.videoCodec = info.videoCodec;
        video.captureTime = info.captureTime;
        video.make = info.make;
        video.model = info.model;
        video.protocol = info.protocol;
        video.hasCover = info.hasCover;

        const TelemetryDetection found = detectTelemetry(info, sidecarOf(params.sidecar));
        video.telemetry = found.source;
        video.fix = found.fix;
        video.damaged = found.damaged;
        video.notRead = found.notRead;
        video.telemetryError = found.error;
        if (found.fix)
            result.type = "GeoVideo";
    } catch (const std::bad_alloc &) {
        throw;  // the memory limit of the worker
    } catch (const FSException &e) {
        // The message names the file by its path
        LOGD << e.what();
        video = VideoProbe();
        video.notRead = "the file cannot be opened";
    } catch (const std::exception &e) {
        // An answer, not a failure of the operation: one video never stops the pass over the files
        video = VideoProbe();
        video.notRead = e.what();
    }
    result.video = std::move(video);
    return result;
}

TrackResult writeTrackFile(const fs::path &path, const fs::path &out, const TrackParams &params) {
    try {
        const Telemetry telemetry =
            readTelemetry(path, sidecarOf(params.sidecar), params.source, params.maxRateHz);
        writeVideoTrack(telemetry, out);
        return {telemetry.samples.size(), telemetry.gateDropped, telemetry.damaged};
    } catch (const FSException &e) {
        LOGD << e.what();
        // The messages of the file system name paths of the server
        if (e.code() == std::errc::no_space_on_device)
            throw FSException("No space left to write the flight track", e.code());
        throw AppException("The flight track cannot be made: a file cannot be read or written");
    }
}

}  // namespace raster
}  // namespace ddb
