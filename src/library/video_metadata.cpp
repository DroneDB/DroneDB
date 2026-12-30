/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#include "video_metadata.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <utility>

#include <cctz/time_zone.h>

#include "cad.h"
#include "embedded_preview.h"
#include "exceptions.h"
#include "gdal_open_policy.h"
#include "logger.h"
#include "mio.h"
#include "stringutil.h"
#include "thermal.h"
#include "timeutil.h"
#include "utf8.h"

namespace ddb
{
    namespace
    {
        constexpr const char *kAccess = "video";
        // Samples closer in time than this are one: no camera has 1000 frames per second, and
        // the glitch gate holds the positions of its first second
        constexpr double kMinSampleStep = 0.001;
        // Times come from divisions: a time this much before the start is at the start
        constexpr double kTimeTolerance = 1e-6;

        // ------------------------------------------------------------- properties

        // The text of a user file ends up in JSON
        std::string utf8OrEmpty(std::string text)
        {
            return utf8::isValid(text) ? text : std::string();
        }

        std::string codecName(const std::string &format)
        {
            if (format == "avc1" || format == "avc3")
                return "h264";
            if (format == "hvc1" || format == "hev1")
                return "hevc";
            std::string name = format;
            str::trim(name);
            const bool printable = std::all_of(name.begin(), name.end(),
                                               [](char c) { return c > ' ' && c <= '~'; });
            return printable ? name : std::string();
        }

        std::optional<double> captureMillis(const std::optional<std::int64_t> &unixSeconds)
        {
            if (!unixSeconds)
                return std::nullopt;
            const auto time = cctz::time_point<cctz::seconds>(cctz::seconds(*unixSeconds));
            if (!isCaptureDate(cctz::convert(time, cctz::utc_time_zone())))
                return std::nullopt;
            return static_cast<double>(*unixSeconds) * 1000.0;
        }

        // "DJI M3T" -> "M3T", "DJI DJI Matrice 4T" -> "Matrice 4T", "DJIMavic3" -> "Mavic3"
        std::string djiModel(std::string name)
        {
            str::trim(name);
            while (name.starts_with("DJI"))
            {
                name.erase(0, 3);
                str::trim(name);
            }
            return name == "UNSPECIFIED" ? std::string() : name;
        }

        // ------------------------------------------------------------- samples

        // The bytes of a sample of a telemetry track; nullopt when it cannot be read
        std::optional<std::string> sampleBytes(const bmff::Movie &movie, const bmff::Track &track,
                                               std::uint32_t index)
        {
            try
            {
                const auto data = movie.readSample(track, index, kMaxTelemetrySampleBytes);
                return std::string(data.begin(), data.end());
            }
            catch (const bmff::BmffException &e)
            {
                LOGV << "Sample " << index << " cannot be read: " << e.what();
                return std::nullopt;
            }
        }

        // The product file of a djmd track, which its first sample states
        DjmdClipMeta clipMetaOf(const bmff::Movie &movie, const bmff::Track &track)
        {
            if (track.tableState != bmff::TableState::Ok || track.sampleCount == 0)
                return {};
            const auto bytes = sampleBytes(movie, track, 0);
            return bytes ? readDjmdClipMeta(*bytes) : DjmdClipMeta{};
        }

        double mediaTimeOf(const bmff::Track &track, std::uint32_t index)
        {
            return track.sample(index).mediaTime;
        }

        // Reads and decodes the samples of one telemetry track, with t the time of the player
        class TrackDecoder
        {
        public:
            TrackDecoder(const bmff::Movie &movie, const bmff::Track &track, const std::string &source)
                : movie_(movie), track_(track), djmd_(source == telemetry_source::kDjmd)
            {
                if (djmd_)
                    protocol_ = utf8OrEmpty(clipMetaOf(movie, track).protocol);
            }

            const std::string &protocol() const { return protocol_; }

            DecodedTelemetry read(std::uint32_t index) const
            {
                const double t = track_.presentationTime(mediaTimeOf(track_, index));
                const auto bytes = sampleBytes(movie_, track_, index);
                if (!bytes)
                {
                    DecodedTelemetry damaged;
                    damaged.status = TelemetryStatus::Damaged;
                    damaged.sample.t = t;
                    return damaged;
                }
                return djmd_ ? decodeDjmdSample(*bytes, protocol_, t) : decodeTextTrackSample(*bytes, t);
            }

        private:
            const bmff::Movie &movie_;
            const bmff::Track &track_;
            bool djmd_;
            std::string protocol_;
        };

        // Takes what a source decoded, counts it and passes the fixes on to the glitch gate, in
        // the order of time and from the start of the video on
        class FixCollector
        {
        public:
            explicit FixCollector(GlitchGate::Keep keep) : gate_(std::move(keep)) {}

            void add(const DecodedTelemetry &decoded)
            {
                if (decoded.status == TelemetryStatus::Damaged)
                {
                    damaged_++;
                    return;
                }
                decoded_++;
                TelemetrySample fix = decoded.sample;
                // A sample that the edit list cuts off is not part of the video
                if (decoded.status != TelemetryStatus::Fix || fix.t < -kTimeTolerance)
                    return;
                fix.t = std::max(fix.t, 0.0);
                if (lastTime_ && fix.t - *lastTime_ < kMinSampleStep)
                    return;
                lastTime_ = fix.t;
                gate_.push(fix);
            }

            void finish() { gate_.finish(); }

            std::size_t damaged() const { return damaged_; }
            std::size_t dropped() const { return gate_.dropped(); }

            // Why the source cannot be read when it had samples and none could be decoded
            std::optional<std::string> failure() const
            {
                if (decoded_ > 0 || damaged_ == 0)
                    return std::nullopt;
                return "none of the " + std::to_string(damaged_) + " samples read can be decoded";
            }

        private:
            GlitchGate gate_;
            std::optional<double> lastTime_;
            std::size_t decoded_ = 0;
            std::size_t damaged_ = 0;
        };

        // The samples of a telemetry track that the build reads: every n-th, and the last one.
        // Detection reads no other one, so that both find the same first position.
        class ReadGrid
        {
        public:
            ReadGrid(const bmff::Track &track, const std::string &source, double maxRateHz)
                : count_(track.sampleCount),
                  step_(source == telemetry_source::kDjmd ? djmdReadStep(track, maxRateHz) : 1)
            {
            }

            std::uint32_t size() const { return count_ == 0 ? 0 : (count_ - 1 + step_ - 1) / step_ + 1; }

            // The sample at a place of the grid (place < size())
            std::uint32_t sample(std::uint32_t place) const
            {
                return static_cast<std::uint32_t>(std::min<std::uint64_t>(std::uint64_t{place} * step_, count_ - 1));
            }

        private:
            // The step of a djmd track that gives a flight track of maxRateHz
            static std::uint32_t djmdReadStep(const bmff::Track &track, double maxRateHz)
            {
                const std::uint32_t count = track.sampleCount;
                double duration = track.duration;
                if (duration <= 0 && count > 1)
                    duration = (mediaTimeOf(track, count - 1) - mediaTimeOf(track, 0)) * count / (count - 1);
                if (duration <= 0)
                    return 1;
                const double step = std::ceil(count / duration / maxRateHz - 0.01);
                return static_cast<std::uint32_t>(std::clamp(step, 1.0, static_cast<double>(count)));
            }

            std::uint32_t count_;
            std::uint32_t step_;
        };

        // The first place of the grid that is not before a media time
        std::uint32_t lowerBound(const bmff::Track &track, const ReadGrid &grid, double mediaTime)
        {
            std::uint32_t first = 0, last = grid.size();
            while (first < last)
            {
                const std::uint32_t middle = first + (last - first) / 2;
                if (mediaTimeOf(track, grid.sample(middle)) < mediaTime)
                    first = middle + 1;
                else
                    last = middle;
            }
            return first;
        }

        // Looks for the first position of a track, until `found`: samples spread over its duration,
        // and where one of them has a position, every sample of the grid from the one before it on.
        // The glitch gate gets those only: a position is confirmed by one about a second later, as in
        // the build, never by the next of the spread ones, whose distance in time would let a wrong
        // position pass.
        void probeTrack(const TrackDecoder &decoder, const bmff::Track &track, const ReadGrid &grid,
                        FixCollector &collector, const std::function<bool()> &found)
        {
            const double end = mediaTimeOf(track, grid.sample(grid.size() - 1));
            // Not before the start of the video
            const double start = std::max(mediaTimeOf(track, 0), -track.timeShift);
            const double step = std::max(1.0, (end - start) / kMaxTelemetryProbes);

            std::uint32_t next = lowerBound(track, grid, start - kTimeTolerance); // the first place not read
            std::size_t reads = 0;
            for (std::size_t k = 0; k < kMaxTelemetryProbes && !found(); k++)
            {
                const double target = start + static_cast<double>(k) * step;
                const std::uint32_t probe = lowerBound(track, grid, target - kTimeTolerance);
                if (probe >= grid.size())
                    break;
                if (probe < next)
                    continue;
                const DecodedTelemetry decoded = decoder.read(grid.sample(probe));
                if (decoded.status != TelemetryStatus::Fix)
                {
                    collector.add(decoded);
                    next = probe + 1;
                    continue;
                }

                next = std::max(next, probe - std::min(probe, kMaxTelemetryBacktrack));
                const double confirmed = mediaTimeOf(track, grid.sample(probe)) + kGateWindowSeconds;
                while (next < grid.size() && !found())
                {
                    if (reads++ == kMaxTelemetryReads)
                        return;
                    const std::uint32_t index = grid.sample(next++);
                    collector.add(decoder.read(index));
                    if (mediaTimeOf(track, index) >= confirmed)
                        break;
                }
            }
        }

        // ------------------------------------------------------------- sources

        std::vector<std::size_t> tracksOf(const VideoInfo &info, const std::string &source)
        {
            std::vector<std::size_t> indices;
            for (const TelemetryTrack &track : info.telemetryTracks)
                if (track.source == source)
                    indices.push_back(track.index);
            return indices;
        }

        // What a source gave to detection
        struct Probe
        {
            std::optional<TelemetrySample> fix;
            std::size_t damaged = 0;
            std::string notRead; // over a limit
            std::string error;   // damaged
        };

        // Runs `read` with a collector that keeps the first fix, and tells what came of it.
        // read(collector, found) stops when found() is true.
        template <typename Read>
        Probe probeSource(Read read)
        {
            Probe probe;
            FixCollector collector([&probe](const TelemetrySample &fix) {
                if (!probe.fix)
                    probe.fix = fix;
            });
            read(collector, [&probe] { return probe.fix.has_value(); });
            collector.finish();
            probe.damaged = collector.damaged();
            if (!probe.fix)
                probe.error = collector.failure().value_or(std::string());
            return probe;
        }

        Probe probeTelemetryTrack(const bmff::Movie &movie, const bmff::Track &track, const std::string &source)
        {
            Probe probe;
            if (track.tableState == bmff::TableState::OverLimit)
                probe.notRead = "the " + source + " track has " + track.tableError;
            else if (track.tableState != bmff::TableState::Ok)
                probe.error = track.tableError;
            else if (track.sampleCount > 0)
            {
                try
                {
                    const TrackDecoder decoder(movie, track, source);
                    const ReadGrid grid(track, source, kMaxTrackRateHz);
                    probe = probeSource([&](FixCollector &collector, const auto &found) {
                        probeTrack(decoder, track, grid, collector, found);
                    });
                }
                catch (const bmff::BmffException &e)
                {
                    probe.error = e.what();
                }
            }
            return probe;
        }

        Probe probeSrt(const fs::path &sidecar)
        {
            try
            {
                return probeSource([&sidecar](FixCollector &collector, const auto &found) {
                    readSrtSidecar(sidecar, [&](const DecodedTelemetry &cue) {
                        collector.add(cue);
                        return !found();
                    });
                });
            }
            catch (const InvalidArgsException &e) // over the size limit
            {
                Probe probe;
                probe.notRead = e.what();
                return probe;
            }
            catch (const FSException &e)
            {
                // The message names the path on the server: it goes to the log only
                LOGD << e.what();
                Probe probe;
                probe.notRead = "the subtitle file cannot be read";
                return probe;
            }
        }

        TelemetrySample locationSample(const Iso6709Position &location)
        {
            TelemetrySample sample;
            sample.lat = location.latitude;
            sample.lon = location.longitude;
            sample.absAlt = location.altitude;
            if (location.altitude) // ISO 6709 does not state the datum of a camera
                sample.altitudeKind = AltitudeKind::Unknown;
            return sample;
        }

        // ------------------------------------------------------------- track

        // Gates and decimates the fixes of a source. read(collector) feeds it.
        template <typename Read>
        Telemetry buildTelemetry(const std::string &source, double maxRateHz, Read read)
        {
            Telemetry telemetry;
            telemetry.source = source;
            Decimator decimator(maxRateHz, [&telemetry](const TelemetrySample &sample) {
                telemetry.samples.push_back(sample);
            });
            FixCollector collector([&decimator](const TelemetrySample &fix) { decimator.push(fix); });
            read(collector);
            collector.finish();
            decimator.finish();
            if (const auto failure = collector.failure())
                throw AppException(*failure);
            telemetry.damaged = collector.damaged();
            telemetry.gateDropped = collector.dropped();
            return telemetry;
        }

        Telemetry readTrackSource(const fs::path &path, const std::string &source, double maxRateHz)
        {
            const VideoInfo info = readVideoInfo(path);
            const bmff::Movie &movie = *info.movie;

            // The first track of the source that has a position, as detection picks it
            std::string failure = "the video has no " + source + " track";
            for (const std::size_t i : tracksOf(info, source))
            {
                const bmff::Track &track = movie.tracks()[i];
                if (track.tableState != bmff::TableState::Ok)
                {
                    failure = track.tableError;
                    continue;
                }
                try
                {
                    const TrackDecoder decoder(movie, track, source);
                    Telemetry telemetry = buildTelemetry(source, maxRateHz, [&](FixCollector &collector) {
                        const ReadGrid grid(track, source, maxRateHz);
                        for (std::uint32_t place = 0; place < grid.size(); place++)
                            collector.add(decoder.read(grid.sample(place)));
                    });
                    telemetry.protocol = decoder.protocol();
                    telemetry.timeMapped = track.timeMapped;
                    if (!telemetry.samples.empty())
                        return telemetry;
                    failure = "there is no position in the " + source + " track";
                }
                catch (const AppException &e)
                {
                    failure = e.what();
                }
            }
            throw AppException(failure);
        }

        // ------------------------------------------------------------- cover

        struct Picture
        {
            std::vector<std::uint8_t> jpeg;
            int width = 0;
            int height = 0;

            int longSide() const { return std::max(width, height); }
        };

        // The JPEG picture that a span of the user data holds
        std::optional<Picture> pictureOf(const bmff::Movie &movie, const std::optional<bmff::Span> &span)
        {
            if (!span)
                return std::nullopt;
            try
            {
                auto data = movie.read(*span, bmff::kMaxCoverBytes);
                const auto images = findJpegImages(data);
                if (images.empty() || images.front().offset != 0)
                    return std::nullopt;
                return Picture{std::move(data), images.front().width, images.front().height};
            }
            catch (const bmff::BmffException &e)
            {
                LOGV << "The picture cannot be read: " << e.what();
                return std::nullopt;
            }
        }

        // DJI "priv" track: the first sample holds pictures after a header. The smallest one that
        // is large enough, else the largest.
        std::optional<Picture> privPicture(const bmff::Movie &movie, int size)
        {
            for (const bmff::Track &track : movie.tracks())
            {
                if (track.format != "priv" || track.tableState != bmff::TableState::Ok || track.sampleCount == 0)
                    continue;
                try
                {
                    const auto data = movie.readSample(track, 0, bmff::kMaxCoverBytes);
                    const auto images = findJpegImages(data);
                    if (images.empty())
                        continue;

                    const auto better = [size](const JpegPreview &a, const JpegPreview &b) {
                        const bool enoughA = std::max(a.width, a.height) >= size;
                        const bool enoughB = std::max(b.width, b.height) >= size;
                        if (enoughA != enoughB)
                            return enoughA;
                        const auto areaA = std::int64_t{a.width} * a.height;
                        const auto areaB = std::int64_t{b.width} * b.height;
                        return enoughA ? areaA < areaB : areaA > areaB;
                    };
                    const auto best = std::min_element(images.begin(), images.end(), better);
                    const auto begin = data.begin() + static_cast<std::ptrdiff_t>(best->offset);
                    return Picture{{begin, begin + static_cast<std::ptrdiff_t>(best->size)},
                                   best->width, best->height};
                }
                catch (const bmff::BmffException &e)
                {
                    LOGV << "The pictures cannot be read: " << e.what();
                }
            }
            return std::nullopt;
        }

        std::optional<Picture> coverPicture(const bmff::Movie &movie, int size)
        {
            auto thumbnail = pictureOf(movie, movie.userData().thumbnail);
            if (thumbnail && thumbnail->longSide() >= size)
                return thumbnail;
            if (auto cover = pictureOf(movie, movie.userData().cover))
                return cover;
            if (auto kept = privPicture(movie, size))
                return kept;
            return thumbnail; // small, but the only picture
        }
    } // namespace

    const std::vector<std::string> &videoExtensions()
    {
        static const std::vector<std::string> extensions = {"mp4", "mov", "m4v", "webm", "avi", "mkv"};
        return extensions;
    }

    bool isVideoFile(const fs::path &path)
    {
        const auto &all = videoExtensions();
        return std::find(all.begin(), all.end(), io::lowerExtension(path)) != all.end();
    }

    bool isReadableVideo(const fs::path &path)
    {
        return io::Path(path).checkExtension({"mp4", "mov", "m4v"});
    }

    VideoInfo readVideoInfo(const fs::path &path)
    {
        gdalopen::requireUserFileOpens(kAccess);

        VideoInfo info;
        info.movie = std::make_shared<const bmff::Movie>(path);
        const bmff::Movie &movie = *info.movie;

        if (movie.duration() > 0)
            info.duration = movie.duration();

        const bmff::Track *video = movie.videoTrack();
        if (video)
        {
            info.width = video->width;
            info.height = video->height;
            info.rotation = video->rotation;
            info.videoCodec = codecName(video->format);
            if (video->sampleCount > 0 && video->duration > 0)
                info.frameRate = video->sampleCount / video->duration;
        }

        info.captureTime = captureMillis(movie.creationTime());
        if (!info.captureTime && video)
            info.captureTime = captureMillis(video->creationTime);

        DjmdClipMeta clip;
        for (std::size_t i = 0; i < movie.tracks().size(); i++)
        {
            const bmff::Track &track = movie.tracks()[i];
            if (track.format == "djmd")
            {
                if (clip.protocol.empty() && clip.model.empty())
                    clip = clipMetaOf(movie, track);
                info.telemetryTracks.push_back({telemetry_source::kDjmd, i});
            }
            else if (track.format == "text" || track.format == "tx3g")
                info.telemetryTracks.push_back({telemetry_source::kSubtitle, i});
        }
        info.protocol = utf8OrEmpty(clip.protocol);

        // The djmd track names the drone. Else the encoder does, when it is one of DJI: any other
        // text names software.
        std::string name = utf8OrEmpty(clip.model);
        if (name.empty() && movie.userData().tool.starts_with("DJI"))
            name = movie.userData().tool;
        if (!name.empty())
        {
            info.make = "DJI";
            info.model = djiModel(name);
        }

        const bmff::UserData &udta = movie.userData();
        auto location = parseIso6709(udta.location);
        if (!location && !udta.location.empty())
        {
            LOGD << "The location of the video is not a position: " << udta.location;
        }
        if (!location)
            location = parseIso6709(udta.quickTimeLocation);
        if (location && isValidFix(location->latitude, location->longitude))
            info.location = location;

        info.hasCover = coverPicture(movie, 0).has_value();
        return info;
    }

    std::optional<fs::path> srtSidecarOf(const fs::path &video)
    {
        return cad::findSidecar(video, "srt");
    }

    TelemetryDetection detectTelemetry(const VideoInfo &info, const std::optional<fs::path> &sidecar)
    {
        gdalopen::requireUserFileOpens(kAccess);

        TelemetryDetection result;
        const auto take = [&result](const std::string &source, const Probe &probe) {
            if (probe.fix)
            {
                result = TelemetryDetection{};
                result.source = source;
                result.fix = probe.fix;
                result.damaged = probe.damaged;
                return true;
            }
            if (result.notRead.empty())
                result.notRead = probe.notRead;
            if (!result.error && !probe.error.empty())
                result.error = TelemetryError{source, probe.error};
            return false;
        };

        for (const std::string source : {telemetry_source::kDjmd, telemetry_source::kSubtitle})
            for (const std::size_t i : tracksOf(info, source))
                if (take(source, probeTelemetryTrack(*info.movie, info.movie->tracks()[i], source)))
                    return result;

        if (sidecar && take(telemetry_source::kSrt, probeSrt(*sidecar)))
            return result;

        if (info.location)
        {
            Probe probe;
            probe.fix = locationSample(*info.location);
            take(telemetry_source::kLocation, probe);
            return result;
        }

        if (!result.notRead.empty())
            result.error.reset();
        return result;
    }

    Telemetry readTelemetry(const fs::path &path, const std::optional<fs::path> &sidecar,
                            const std::string &source, double maxRateHz)
    {
        gdalopen::requireUserFileOpens(kAccess);
        if (!(maxRateHz > 0))
            throw InvalidArgsException("The rate of a flight track must be positive");

        if (source == telemetry_source::kDjmd || source == telemetry_source::kSubtitle)
            return readTrackSource(path, source, maxRateHz);

        if (source == telemetry_source::kSrt)
        {
            if (!sidecar)
                throw AppException("The video has no subtitle file");
            Telemetry telemetry = buildTelemetry(source, maxRateHz, [&sidecar](FixCollector &collector) {
                readSrtSidecar(*sidecar, [&collector](const DecodedTelemetry &cue) {
                    collector.add(cue);
                    return true;
                });
            });
            if (telemetry.samples.empty())
                throw AppException("There is no position in the subtitle file");
            return telemetry;
        }

        if (source == telemetry_source::kLocation)
        {
            const VideoInfo info = readVideoInfo(path);
            if (!info.location)
                throw AppException("The video has no start location");
            Telemetry telemetry;
            telemetry.source = source;
            telemetry.samples.push_back(locationSample(*info.location)); // one fix: nothing to gate
            return telemetry;
        }

        throw InvalidArgsException("Unknown telemetry source: " + source);
    }

    std::optional<VideoCover> readVideoCover(const fs::path &path, int thumbSize)
    {
        gdalopen::requireUserFileOpens(kAccess);

        const bmff::Movie movie(path);
        auto picture = coverPicture(movie, thumbSize);
        if (!picture)
            return std::nullopt;

        VideoCover cover;
        const bmff::Track *video = movie.videoTrack();
        if (video && picture->width != picture->height && video->width != video->height &&
            (picture->width > picture->height) != (video->width > video->height))
            cover.rotation = video->rotation;
        cover.jpeg = std::move(picture->jpeg);
        return cover;
    }

    bool isThermalVideo(const fs::path &video, const std::string &make, const std::string &model)
    {
        if (!make.empty() && !isDjiMake(make))
            return isThermalImageFromExif(make, model);
        return io::toUtf8(video.filename()).starts_with("DJI_") && io::toUtf8(video.stem()).ends_with("_T");
    }
} // namespace ddb
