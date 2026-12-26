/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef DJI_TELEMETRY_H
#define DJI_TELEMETRY_H

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "fs.h"

// The flight data of DJI videos: the samples of the binary metadata track ("djmd"), the captions
// (SRT file next to the video, or text track inside it), and what both need to become a track,
// the glitch gate and the decimation. A value that a source does not state stays empty.
namespace ddb
{
    // Limits on what is read from a user file
    inline constexpr std::size_t kMaxTelemetrySampleBytes = 64 * 1024;
    inline constexpr std::size_t kMaxCaptionBytes = 4 * 1024;
    inline constexpr std::uintmax_t kMaxSrtBytes = 256ULL * 1024 * 1024;

    // The glitch gate: a fix that needs a higher horizontal speed, measured over at least this
    // time, is a wrong position. The fastest DJI drones fly at about 40 m/s. A speed from one
    // frame to the next cannot be used: DJI repeats a position for some frames and then jumps.
    inline constexpr double kGateMaxSpeed = 60.0;     // m/s
    inline constexpr double kGateWindowSeconds = 1.0; // s

    enum class AltitudeKind
    {
        Absolute,     // as the drone reports it, the datum depends on the model
        AboveTakeoff, // height above the take-off point
        Unknown       // one altitude of which the source does not state the datum
    };

    // "absolute", "aboveTakeoff" or "unknown"
    const char *altitudeKindName(AltitudeKind kind);

    // Angles in degrees. The yaw is a heading from north.
    struct Attitude
    {
        std::optional<double> yaw;
        std::optional<double> pitch;
        std::optional<double> roll;
    };

    struct TelemetrySample
    {
        double t = 0.0; // seconds on the timeline of the video
        double lat = 0.0;
        double lon = 0.0;
        std::optional<double> absAlt; // m, absolute or of unknown datum
        std::optional<double> relAlt; // m above take-off
        // What altitude() is; empty when there is no altitude
        std::optional<AltitudeKind> altitudeKind;
        Attitude drone;
        Attitude gimbal;
        std::optional<double> focal35; // mm, 35 mm equivalent
        std::optional<double> zoom;    // digital zoom ratio

        // The altitude of the position: absAlt, else relAlt
        std::optional<double> altitude() const { return absAlt ? absAlt : relAlt; }
    };

    enum class TelemetryStatus
    {
        Fix,        // decoded, with a valid position
        NoPosition, // decoded, with no position
        Damaged     // cannot be decoded
    };

    struct DecodedTelemetry
    {
        TelemetryStatus status = TelemetryStatus::NoPosition;
        // The position and its values when status is Fix; else only t is set
        TelemetrySample sample;
    };

    // Whether latitude and longitude are a position: in range and not (0, 0), which is what a
    // drone writes while it has no position
    bool isValidFix(double lat, double lon);

    // What the first sample of a djmd track states about the clip; empty strings for what it does
    // not state (a later sample, or a damaged one)
    struct DjmdClipMeta
    {
        std::string protocol; // the product file, for example "dvtm_wm265t.proto"
        std::string model;    // for example "DJI M3T"
    };

    DjmdClipMeta readDjmdClipMeta(std::string_view sample);

    // Decodes one sample of a djmd track. `protocol` is the one of the first sample of the track:
    // it decides the unit of positions that state none, and whether the gimbal yaw is a heading
    // from north.
    DecodedTelemetry decodeDjmdSample(std::string_view sample, std::string_view protocol, double t);

    // Reads the flight data of one DJI caption, of an SRT file or of a text track. The text ends
    // at its first NUL. A text that is not a DJI caption has no position.
    DecodedTelemetry parseDjiCaption(std::string_view text, double t);

    // The same for one sample of a QuickTime text or tx3g track, where the length of the text
    // (16 bits, big-endian) comes before it
    DecodedTelemetry decodeTextTrackSample(std::string_view sample, double t);

    // Streams the cues of an SRT file to `visit`, in the order of the file, with t the start of
    // the cue. A cue that is too long or whose time cannot be read is Damaged. It stops when
    // `visit` returns false. A file with no timecode has no cue.
    // @throws std::logic_error in a process that is not the raster helper,
    //         InvalidArgsException when the file is over kMaxSrtBytes, FSException when it
    //         cannot be read
    void readSrtSidecar(const fs::path &path,
                        const std::function<bool(const DecodedTelemetry &)> &visit);

    // Drops the wrong positions of a sequence of valid fixes given in time order.
    //
    // A fix is kept when its speed from the last kept fix at least kGateWindowSeconds older (else
    // from the first kept one) is at most kGateMaxSpeed. The first fix has nothing before it: it
    // is kept when the first fix that comes kGateWindowSeconds or more later is within that speed,
    // or when there is no such fix; else the next one is tried. A fix is compared with that one
    // only, because the distance that is allowed grows with the time: a later fix of a long clip
    // would confirm any glitch.
    class GlitchGate
    {
      public:
        using Keep = std::function<void(const TelemetrySample &)>;

        // `keep` receives each kept fix, in order, as soon as it is decided
        explicit GlitchGate(Keep keep);

        void push(const TelemetrySample &fix);
        // Ends the source: decides about the fixes that were waiting for a later one
        void finish();

        // How many fixes were dropped
        std::size_t dropped() const { return dropped_; }

      private:
        struct Point
        {
            double t;
            double lat;
            double lon;
        };

        void acceptFirst();
        void accept(const TelemetrySample &fix);
        void judge(const TelemetrySample &fix);

        Keep keep_;
        std::deque<TelemetrySample> waiting_; // while no first fix is confirmed
        std::deque<Point> recent_;            // the kept fixes a speed can be measured from
        std::size_t dropped_ = 0;
    };

    struct GatedTrack
    {
        std::vector<TelemetrySample> samples;
        std::size_t dropped = 0;
    };

    // GlitchGate over the fixes of a whole track
    GatedTrack gateGlitches(const std::vector<TelemetrySample> &fixes);

    // Keeps at most maxRateHz samples per second (maxRateHz > 0), and always the first and the
    // last one. The times of the result increase: a sample that is not later than the one kept
    // before it is left out. To be applied after the gate.
    class Decimator
    {
      public:
        using Keep = std::function<void(const TelemetrySample &)>;

        Decimator(double maxRateHz, Keep keep);

        void push(const TelemetrySample &sample);
        // Ends the source: the last sample is kept
        void finish();

      private:
        Keep keep_;
        double step_;
        std::optional<double> keptAt_;
        std::optional<TelemetrySample> last_;
    };

    // Decimator over the samples of a whole track
    std::vector<TelemetrySample> decimateTrack(const std::vector<TelemetrySample> &samples,
                                               double maxRateHz);
} // namespace ddb

#endif // DJI_TELEMETRY_H
