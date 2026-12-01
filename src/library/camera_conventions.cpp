/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#include "camera_conventions.h"

#include <string_view>

#include "stringutil.h"

namespace ddb
{

    namespace
    {
        // What a make writes differently from the rest. A make that is not here writes the angles of
        // Xmp.Camera.* in the body convention (the pitch is 0 for the nadir; it is what ODM and the
        // cameras of fixed-wing drones do) and the EXIF date and time in local time.
        struct MakeConvention
        {
            const char *make; // trimmed, compared without case
            AngleConvention cameraXmpAngles;
            bool exifTimeIsUtc;
            bool convertedWithoutRollAxis; // by the versions that did not store the axis of the roll
        };

        constexpr MakeConvention makeConventions[] = {
            {"dji", AngleConvention::Gimbal, false, false},
            {"hasselblad", AngleConvention::Gimbal, false, false}, // the camera of a DJI drone
            {"micasense", AngleConvention::Body, true, false},
            {"sensefly", AngleConvention::Body, false, true},
        };

        constexpr MakeConvention otherMakes = {"", AngleConvention::Body, false, false};

        const MakeConvention &conventionOf(const std::string &make)
        {
            const std::string_view name = str::trimView(make);
            for (const auto &convention : makeConventions)
                if (str::iequals(name, convention.make))
                    return convention;
            return otherMakes;
        }
    } // namespace

    AngleConvention angleConventionOf(const std::string &tagKey, const std::string &make)
    {
        if (!str::startsWithCI(tagKey, "Xmp.Camera."))
            return AngleConvention::Gimbal;
        return conventionOf(make).cameraXmpAngles;
    }

    bool hasConvertedAnglesWithoutRollAxis(const std::string &make)
    {
        return conventionOf(make).convertedWithoutRollAxis;
    }

    bool writesUtcCaptureTime(const std::string &make)
    {
        return conventionOf(make).exifTimeIsUtc;
    }

}
