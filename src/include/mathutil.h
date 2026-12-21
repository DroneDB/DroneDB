/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

#ifndef MATHUTIL_H
#define MATHUTIL_H

#include <cmath>
#include <numbers>
#include <type_traits>

namespace ddb {

// The one definition of pi. M_PI is not standard C++ (MSVC hides it behind _USE_MATH_DEFINES),
// so it must not be used or redefined.
inline constexpr double kPi = std::numbers::pi;

// True when value is a positive integral power of two (1, 2, 4, ...).
template <typename T>
constexpr bool isPowerOfTwo(T value) {
    static_assert(std::is_integral_v<T>, "isPowerOfTwo needs an integral type");
    return value > 0 && (value & (value - 1)) == 0;
}

// The conversion factor. `x * kDegToRad` is not `deg2rad(x)`: that one is `(x * kPi) / 180.0`,
// which rounds differently in the last bit for some x. Code that always multiplied by the factor
// keeps doing so (its results are pinned by the golden outputs of the geo and raster tests).
inline constexpr double kDegToRad = kPi / 180.0;

constexpr double rad2deg(double rad) noexcept {
    return (rad * 180.0) / kPi;
}

constexpr double deg2rad(double deg) noexcept {
    return (deg * kPi) / 180.0;
}

// The distance in meters between two positions (longitude, latitude in degrees) on WGS 84, with the
// Earth taken as a sphere of the equatorial radius (haversine): for distances of a profile or of a
// neighbour, not for a survey.
inline double haversineMeters(double lon1, double lat1, double lon2, double lat2) {
    constexpr double kWgs84RadiusM = 6378137.0;
    const double dLat = (lat2 - lat1) * kDegToRad;
    const double dLon = (lon2 - lon1) * kDegToRad;
    const double a = std::sin(dLat / 2) * std::sin(dLat / 2) +
                     std::cos(lat1 * kDegToRad) * std::cos(lat2 * kDegToRad) * std::sin(dLon / 2) * std::sin(dLon / 2);
    const double c = 2.0 * std::atan2(std::sqrt(a), std::sqrt(1.0 - a));
    return kWgs84RadiusM * c;
}

}  // namespace ddb

#endif  // MATHUTIL_H
