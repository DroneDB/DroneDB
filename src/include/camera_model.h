/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef CAMERA_MODEL_H
#define CAMERA_MODEL_H

#include <array>
#include <optional>

#include "exif.h"
#include "geo.h"
#include "json_fwd.h"

namespace ddb
{

    /// A position in an image, in pixels from its upper-left corner
    struct ImagePosition
    {
        double x;
        double y;
    };

    /// The value of the property cameraRollAxis of a camera whose roll turns it about the flight axis.
    /// A camera that rolls about its optical axis has no such property, nor has an entry that an older version
    /// indexed (camera_conventions.h says which makes of those roll about the flight axis).
    constexpr const char *ForwardRollAxisName = "forward";

    /// Why an image has no footprint, when its camera is known
    enum class FootprintRefusal
    {
        None,
        /// The camera is not above the ground: its height above the ground is 0 or less
        NoHeight,
        /// A corner of the image looks less than 10 degrees below the horizon, where a footprint on flat
        /// ground is not a place that can be told from the camera
        NearHorizon,
        /// The XMP packet of the photo is damaged and the flight height or the camera angles could not be
        /// read from it as numbers: a footprint from what is left would be a guess
        XmpDamaged
    };

    /// The reason in words, for a message to the user
    const char *footprintRefusalText(FootprintRefusal refusal);

    /// Where the corners of the image are on the ground, in metres east and north of the point under the
    /// camera; none when the image has no footprint
    struct Footprint
    {
        FootprintRefusal refusal = FootprintRefusal::None;
        /// Upper left, lower left, lower right and upper right of the image
        std::array<Projected2D, 4> corners;
    };

    /// The camera of a drone image over flat ground, from the sensor size, the focal length, the
    /// orientation of the camera and the height above the ground. The footprint of the image and the
    /// position of a ground point in the image are the two directions of one model, so they agree: a
    /// corner of the footprint is a corner of the image.
    ///
    /// The camera is a pinhole that looks along its optical axis, turned by the aerospace attitude of the
    /// orientation (yaw about the vertical, then pitch, then roll about the axis of the roll) in a frame
    /// of x north, y east and z down. A camera of the Optical roll axis looks along the x axis of the
    /// body, its right is y and the bottom of its image is z. A camera of the Forward roll axis looks along
    /// z (down), its right is y and the top of its image is x; its pitch is 90 degrees less than the
    /// pitch of the model and its roll is the opposite one. The footprint is where the rays through the
    /// corners of the sensor meet the flat ground.
    ///
    /// The ground is measured in metres from the point under the camera, x east and y north in the
    /// frame of a grid (UTM), as the footprint is built in.
    class CameraModel
    {
    public:
        CameraModel(const SensorSize &sensorSize, const Focal &focal, const CameraOrientation &orientation,
                    double relAltitude);

        /// The camera of an indexed image, from the properties the index stores (sensorWidth, sensorHeight,
        /// focalLength, the camera orientation with cameraRollAxis, width and height). Empty when one is
        /// missing, or the orientation was not read from the image (it is then a guess, not something to
        /// place a marker by)
        static std::optional<CameraModel> fromProperties(const json &properties, double relAltitude);

        /// The height above the ground of a drone, as the footprint reads it: a GPS altitude of 0 means
        /// that the altitude is unknown, and the ground is then at the height above ground itself
        static double groundHeight(double gpsAltitude, double relAltitude);

        /// The height above the ground that the footprint of the image was built with, from the GPS
        /// altitude of the image and the height of its footprint (the inverse of groundHeight)
        static double relAltitudeOf(double gpsAltitude, double groundHeight);

        const CameraOrientation &orientation() const { return orientation_; }

        /// What the camera sees on the ground. There is none when the height above the ground is not
        /// positive, and when a ray through a corner of the image is less than 10 degrees below the horizon
        /// (a ray that is exactly 10 degrees below it has one: there is no tolerance, the rays are
        /// compared as they are computed)
        Footprint footprint() const;

        /// The size of the image, for imagePosition (set by fromProperties)
        void setImageSize(int width, int height);
        int imageWidth() const { return width_; }
        int imageHeight() const { return height_; }

        /// Where a ground point is in the image, the ground point being metres east and north of the
        /// point under the camera: the inverse of footprint. Empty when the image size is not known, the
        /// height above the ground is not positive, the point is behind the camera, or the point is not in
        /// the image (the sensor is the image: a point outside it is outside the footprint)
        std::optional<ImagePosition> imagePosition(double east, double north) const;

    private:
        SensorSize sensorSize_;
        Focal focal_;
        CameraOrientation orientation_;
        double relAltitude_;
        // The attitude of the body of the camera, row by row: it turns a vector of the body into one of the
        // frame of the ground (north, east, down)
        std::array<double, 9> attitude_;
        int width_ = 0;
        int height_ = 0;
    };

}

#endif // CAMERA_MODEL_H
