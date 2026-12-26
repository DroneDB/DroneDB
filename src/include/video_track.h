/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef VIDEO_TRACK_H
#define VIDEO_TRACK_H

#include <string>

#include "fs.h"
#include "video_metadata.h"

// The flight track of a video as a GeoJSON file: a LineString with one array per value, parallel
// to its positions, or a Point when there is one position only. A value that a sample does not
// have is null and an array with no value is left out: nothing is made up.
namespace ddb
{
    // @throws InvalidArgsException without samples
    std::string videoTrackGeoJson(const Telemetry &telemetry);

    // Writes videoTrackGeoJson to `out`: a reader sees the previous file or the whole new one
    // @throws as videoTrackGeoJson, FSException when the file cannot be written
    void writeVideoTrack(const Telemetry &telemetry, const fs::path &out);
} // namespace ddb

#endif // VIDEO_TRACK_H
