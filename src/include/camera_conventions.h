/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef CAMERA_CONVENTIONS_H
#define CAMERA_CONVENTIONS_H

#include <string>

namespace ddb
{

    /// How the angles of a camera are written. The gimbal convention is the one of a gimbal: the
    /// pitch is -90 when the camera looks straight down and the roll turns the camera about its
    /// optical axis. The body convention is the one of the tags of a camera fixed to the airframe
    /// (Xmp.Camera.*): the pitch is 0 when the camera looks straight down and the roll turns the
    /// camera about the flight axis, positive to the left.
    enum class AngleConvention
    {
        Gimbal,
        Body
    };

    /// The convention of an angle read from the XMP tag `tagKey` of an image of `make`. The tags of
    /// a drone (Xmp.drone-dji.*) are always the gimbal convention. Xmp.Camera.* is the body
    /// convention, except for the makes whose cameras write the gimbal angles there.
    AngleConvention angleConventionOf(const std::string &tagKey, const std::string &make);

    /// Whether the angles of `make` in an index entry without the axis of the roll (cameraRollAxis) are the
    /// converted ones of the body convention: versions that did not store the axis converted only those of some
    /// makes, and kept the other ones as the camera wrote them
    bool hasConvertedAnglesWithoutRollAxis(const std::string &make);

    /// Whether the cameras of `make` write the EXIF date and time in UTC, not in local time
    bool writesUtcCaptureTime(const std::string &make);

}

#endif // CAMERA_CONVENTIONS_H
