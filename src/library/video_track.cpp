/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#include "video_track.h"

#include <algorithm>
#include <cmath>
#include <utility>

#include "exceptions.h"
#include "json.h"
#include "mio.h"

namespace ddb
{
    namespace
    {
        // Positions to about a centimetre, the other values to a hundredth
        constexpr double kDegreeScale = 1e7;
        constexpr double kValueScale = 100.0;
        constexpr double kTimeScale = 1000.0; // times to the millisecond

        std::optional<double> rounded(std::optional<double> value, double scale)
        {
            if (!value)
                return std::nullopt;
            const double result = std::round(*value * scale) / scale;
            return std::isfinite(result) ? std::optional<double>(result) : std::nullopt;
        }

        // Adds the array of one value of the samples, unless no sample has it
        template <typename Value>
        void addArray(json &properties, const char *name, const std::vector<TelemetrySample> &samples,
                      Value value)
        {
            json array = json::array();
            bool any = false;
            for (const TelemetrySample &sample : samples)
            {
                const std::optional<double> v = rounded(value(sample), kValueScale);
                any = any || v.has_value();
                array.push_back(v ? json(*v) : json(nullptr));
            }
            if (any)
                properties[name] = std::move(array);
        }
    } // namespace

    std::string videoTrackGeoJson(const Telemetry &telemetry)
    {
        const std::vector<TelemetrySample> &samples = telemetry.samples;
        if (samples.empty())
            throw InvalidArgsException("A flight track needs a position");

        // A track has one kind of altitude, that of its first sample. An altitude of another kind
        // is as good as none, and the positions have three values only when all have it.
        const std::optional<AltitudeKind> kind = samples.front().altitudeKind;
        const auto altitudeOf = [&kind](const TelemetrySample &sample)
        {
            return kind && sample.altitudeKind == kind ? rounded(sample.altitude(), kValueScale)
                                                       : std::nullopt;
        };
        const bool threeDimensions = std::all_of(samples.begin(), samples.end(),
                                                 [&](const TelemetrySample &s)
                                                 { return altitudeOf(s).has_value(); });

        const auto position = [&](const TelemetrySample &sample)
        {
            json p = json::array(
                {*rounded(sample.lon, kDegreeScale), *rounded(sample.lat, kDegreeScale)});
            if (threeDimensions)
                p.push_back(*altitudeOf(sample));
            return p;
        };

        json properties = {{"source", telemetry.source},
                           {"timeMapped", telemetry.timeMapped},
                           {"gateDropped", telemetry.gateDropped}};
        if (!telemetry.protocol.empty())
            properties["protocol"] = telemetry.protocol;
        if (threeDimensions)
            properties["altitudeKind"] = altitudeKindName(*kind);

        json geometry;
        if (samples.size() == 1) // a line needs two positions
            geometry = {{"type", "Point"}, {"coordinates", position(samples.front())}};
        else
        {
            json coordinates = json::array();
            json times = json::array();
            for (const TelemetrySample &sample : samples)
            {
                coordinates.push_back(position(sample));
                times.push_back(*rounded(sample.t, kTimeScale));
            }
            geometry = {{"type", "LineString"}, {"coordinates", std::move(coordinates)}};
            properties["t"] = std::move(times);

            using S = const TelemetrySample &;
            addArray(properties, "relAlt", samples, [](S s) { return s.relAlt; });
            addArray(properties, "gimbalYaw", samples, [](S s) { return s.gimbal.yaw; });
            addArray(properties, "gimbalPitch", samples, [](S s) { return s.gimbal.pitch; });
            addArray(properties, "gimbalRoll", samples, [](S s) { return s.gimbal.roll; });
            addArray(properties, "droneYaw", samples, [](S s) { return s.drone.yaw; });
            addArray(properties, "dronePitch", samples, [](S s) { return s.drone.pitch; });
            addArray(properties, "droneRoll", samples, [](S s) { return s.drone.roll; });
            addArray(properties, "focal35", samples, [](S s) { return s.focal35; });
            addArray(properties, "zoom", samples, [](S s) { return s.zoom; });
        }

        return json{{"type", "Feature"},
                    {"geometry", std::move(geometry)},
                    {"properties", std::move(properties)}}
            .dump();
    }

    void writeVideoTrack(const Telemetry &telemetry, const fs::path &out)
    {
        io::writeFileAtomic(out, videoTrackGeoJson(telemetry), "flight track");
    }
} // namespace ddb
