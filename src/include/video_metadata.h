/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef VIDEO_METADATA_H
#define VIDEO_METADATA_H

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "bmff.h"
#include "dji_telemetry.h"
#include "fs.h"
#include "iso6709.h"

/**
 * What libddb reads of an MP4, M4V or MOV video: its properties, where its flight data is, the
 * flight data itself and the picture it keeps of itself.
 *
 * A video is an upload of a user. Every function here that opens it (or the subtitle file next to
 * it) runs only in the raster helper and throws std::logic_error in any other process
 * (gdalopen::requireUserFileOpens). srtSidecarOf and isThermalVideo only look at names, so the
 * host calls them, and the other functions that only look at names.
 */
namespace ddb
{
    // Where the positions of a video come from, as the entry stores it. In the order in which
    // detection tries them.
    namespace telemetry_source
    {
        inline constexpr const char *kDjmd = "djmd";         // the DJI metadata track
        inline constexpr const char *kSubtitle = "subtitle"; // a caption track inside the video
        inline constexpr const char *kSrt = "srt";           // the .SRT file next to the video
        inline constexpr const char *kLocation = "location"; // the one start location (ISO 6709)
    }

    // The extensions of videos, lowercase, without the dot
    const std::vector<std::string> &videoExtensions();
    // Whether the file is a video by its name, and whether it is of a format that is read (MP4,
    // M4V, MOV): a WebM, AVI or Matroska video is kept as a file, nothing of it is read
    bool isVideoFile(const fs::path &path);
    bool isReadableVideo(const fs::path &path);

    // Detection looks for a position in at most this many samples of a track, spread over its duration
    inline constexpr std::size_t kMaxTelemetryProbes = 120;
    // Where one has a position, it reads the samples around it as the build does, to give the first
    // position of the flight track: at most this many before it, and this many in all
    inline constexpr std::uint32_t kMaxTelemetryBacktrack = 600;
    inline constexpr std::size_t kMaxTelemetryReads = 1200;
    // A track holds at most this many samples per second
    inline constexpr double kMaxTrackRateHz = 10.0;

    // A track of the video that can hold flight data
    struct TelemetryTrack
    {
        std::string source;    // kDjmd or kSubtitle
        std::size_t index = 0; // in VideoInfo::movie->tracks()
    };

    // A value that the file does not state is empty, "" or 0
    struct VideoInfo
    {
        std::shared_ptr<const bmff::Movie> movie; // the boxes that were read
        std::uint32_t width = 0;                  // as a player shows it, after the rotation
        std::uint32_t height = 0;
        int rotation = 0;                  // degrees clockwise: 0, 90, 180, 270
        std::optional<double> duration;    // s
        std::optional<double> frameRate;   // frames per second
        std::string videoCodec;            // "h264", "hevc", ..., else the format of the file
        std::optional<double> captureTime; // ms since the Unix epoch
        std::string make;
        std::string model;
        std::string protocol; // the product file of the djmd track
        std::optional<Iso6709Position> location; // the start location, when it is a valid position
        bool hasCover = false;                   // readVideoCover finds a picture
        std::vector<TelemetryTrack> telemetryTracks;
    };

    // @throws bmff::BmffException when the file cannot be read as a video (no whole moov box, a
    //         limit of the whole file), FSException when it cannot be opened
    VideoInfo readVideoInfo(const fs::path &path);

    // The subtitle file of a video: same folder and stem, .srt, .SRT or .Srt. A file that an
    // IgnoredSidecarScope of this thread ignores is not one. The file is not opened.
    std::optional<fs::path> srtSidecarOf(const fs::path &video);

    // A source of flight data that cannot be read
    struct TelemetryError
    {
        std::string source;
        std::string reason;
    };

    struct TelemetryDetection
    {
        std::string source;                 // of the first fix; "" when no source gives one
        std::optional<TelemetrySample> fix; // the first position that passes the glitch gate
        std::size_t damaged = 0;            // samples of that source that could not be decoded
        // Only when no source gives a fix. A source that is over a limit was not read (notRead,
        // the reason); else a source that is damaged is told (error).
        std::string notRead;
        std::optional<TelemetryError> error;
    };

    // The first source that gives a position: the djmd track, a caption track, the subtitle file
    // `sidecar`, the start location. `info` is that of the video.
    TelemetryDetection detectTelemetry(const VideoInfo &info, const std::optional<fs::path> &sidecar);

    // The positions of a video over time
    struct Telemetry
    {
        std::string source;
        std::string protocol; // djmd only
        // false when the times are not those of the player (an edit list that is not mapped)
        bool timeMapped = true;
        // Without wrong positions, at most maxRateHz per second; t increases, from 0 up
        std::vector<TelemetrySample> samples;
        std::size_t gateDropped = 0; // positions the glitch gate took out
        std::size_t damaged = 0;     // samples or captions that could not be decoded
    };

    // Reads one source, the one that detection named: no other one is tried. For "srt" the
    // subtitle file is `sidecar` and the video is not opened.
    // @throws AppException with the reason when the source cannot be read or has no position,
    //         InvalidArgsException for an unknown source or a rate that is not positive
    Telemetry readTelemetry(const fs::path &path, const std::optional<fs::path> &sidecar,
                            const std::string &source, double maxRateHz);

    // The picture a video keeps of itself
    struct VideoCover
    {
        std::vector<std::uint8_t> jpeg;
        // Degrees clockwise to turn the picture by: the rotation of the video when one of the two
        // is in portrait and the other in landscape, else 0
        int rotation = 0;
    };

    // The picture for a thumbnail of thumbSize pixels on the long side: the small picture of the
    // video when it is that large, else its cover, else the pictures of its DJI "priv" track.
    // nullopt when the video keeps none.
    // @throws as readVideoInfo
    std::optional<VideoCover> readVideoCover(const fs::path &path, int thumbSize);

    // Whether a video is one of a thermal camera (sensorCategory "thermal"). A DJI video by its
    // name alone (DJI_..._T, one file per camera): the visible streams of a thermal drone have the
    // model of the drone with the thermal camera. Any other camera by its make and model.
    bool isThermalVideo(const fs::path &video, const std::string &make, const std::string &model);
} // namespace ddb

#endif // VIDEO_METADATA_H
