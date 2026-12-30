/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef ISO6709_H
#define ISO6709_H

#include <optional>
#include <string_view>

namespace ddb
{
    /** A position in degrees; the altitude is in metres */
    struct Iso6709Position
    {
        double latitude = 0;
        double longitude = 0;
        std::optional<double> altitude;
    };

    /**
     * @brief Parses a position in the ISO 6709 form of video files, "[+-]lat[+-]lon[+-]alt"
     * (+46.839139-91.999828+25.700/).
     *
     * The altitude is optional. The text ends at a '/', a NUL or a letter (the name of a
     * reference system). A camera that writes the altitude with no sign
     * (+42.380394+141.0343930.000) gives the latitude and the longitude: where its longitude
     * ends is not known, so there is no altitude.
     *
     * @return std::nullopt without at least a latitude and a longitude. Their range is not checked
     */
    std::optional<Iso6709Position> parseIso6709(std::string_view text);
}

#endif // ISO6709_H
