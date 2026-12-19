/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#include "camera_model.h"

#include <cmath>

#include "camera_conventions.h"
#include "geo.h"
#include "json.h"
#include "mathutil.h"

namespace ddb
{

    namespace
    {
        using Vector = std::array<double, 3>;
        using Matrix = std::array<double, 9>; // row by row

        // The sine of the angle below the horizon under which a ray has to go to meet the ground in a place
        // that is told from the camera (10 degrees): the footprint is not given for a corner that is above it
        const double MinimumRayDown = std::sin(ddb::deg2rad(10.0));

        Matrix multiply(const Matrix &a, const Matrix &b)
        {
            Matrix result{};
            for (int row = 0; row < 3; row++)
                for (int column = 0; column < 3; column++)
                    for (int k = 0; k < 3; k++)
                        result[row * 3 + column] += a[row * 3 + k] * b[k * 3 + column];
            return result;
        }

        Vector rotate(const Matrix &m, const Vector &v)
        {
            return {m[0] * v[0] + m[1] * v[1] + m[2] * v[2], m[3] * v[0] + m[4] * v[1] + m[5] * v[2],
                    m[6] * v[0] + m[7] * v[1] + m[8] * v[2]};
        }

        // The inverse of a rotation: its transpose
        Vector rotateBack(const Matrix &m, const Vector &v)
        {
            return {m[0] * v[0] + m[3] * v[1] + m[6] * v[2], m[1] * v[0] + m[4] * v[1] + m[7] * v[2],
                    m[2] * v[0] + m[5] * v[1] + m[8] * v[2]};
        }

        double dot(const Vector &a, const Vector &b)
        {
            return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
        }

        // The aerospace attitude of yaw, pitch and roll (degrees): Rz(yaw) Ry(pitch) Rx(roll)
        Matrix attitudeOf(double yaw, double pitch, double roll)
        {
            const double cy = std::cos(ddb::deg2rad(yaw)), sy = std::sin(ddb::deg2rad(yaw));
            const double cp = std::cos(ddb::deg2rad(pitch)), sp = std::sin(ddb::deg2rad(pitch));
            const double cr = std::cos(ddb::deg2rad(roll)), sr = std::sin(ddb::deg2rad(roll));
            const Matrix rz = {cy, -sy, 0, sy, cy, 0, 0, 0, 1};
            const Matrix ry = {cp, 0, sp, 0, 1, 0, -sp, 0, cp};
            const Matrix rx = {1, 0, 0, 0, cr, -sr, 0, sr, cr};
            return multiply(rz, multiply(ry, rx));
        }

        // The axes of the camera in the frame of its body (x forward, y right, z down)
        struct Axes
        {
            Vector optical; // where the camera looks
            Vector right;   // the right of the image
            Vector up;      // the top of the image
        };

        Axes axesOf(RollAxis rollAxis)
        {
            if (rollAxis == RollAxis::Forward)
                return {{0, 0, 1}, {0, 1, 0}, {1, 0, 0}};
            return {{1, 0, 0}, {0, 1, 0}, {0, 0, -1}};
        }

        // A finite number of a property, or nothing
        std::optional<double> numberOf(const json &properties, const char *name)
        {
            const auto it = properties.find(name);
            if (it == properties.end() || !it->is_number())
                return std::nullopt;
            const double value = it->get<double>();
            return std::isfinite(value) ? std::optional<double>(value) : std::nullopt;
        }

        // A positive finite number of a property, or nothing
        std::optional<double> positiveOf(const json &properties, const char *name)
        {
            const auto value = numberOf(properties, name);
            return value && *value > 0.0 ? value : std::nullopt;
        }
    } // namespace

    const char *footprintRefusalText(FootprintRefusal refusal)
    {
        switch (refusal)
        {
        case FootprintRefusal::NoHeight:
            return "the camera is not above the ground (its height above the ground is 0 or less)";
        case FootprintRefusal::NearHorizon:
            return "the camera looks too close to the horizon (a corner of the image is less than 10 degrees "
                   "below it)";
        case FootprintRefusal::XmpDamaged:
            return "the XMP metadata of the photo is damaged and its flight height or camera angles are missing";
        case FootprintRefusal::None:
            break;
        }
        return "";
    }

    CameraModel::CameraModel(const SensorSize &sensorSize, const Focal &focal, const CameraOrientation &orientation,
                             double relAltitude)
        : sensorSize_(sensorSize), focal_(focal), orientation_(orientation), relAltitude_(relAltitude)
    {
        // The pitch of a camera that looks down is 90 degrees for the pitch of its body, and its roll turns
        // the other way
        attitude_ = orientation.rollAxis == RollAxis::Forward
                        ? attitudeOf(orientation.yaw, orientation.pitch + 90.0, -orientation.roll)
                        : attitudeOf(orientation.yaw, orientation.pitch, orientation.roll);
    }

    std::optional<CameraModel> CameraModel::fromProperties(const json &properties, double relAltitude)
    {
        if (!properties.is_object())
            return std::nullopt;

        const auto oriented = properties.find("hasCameraOrientation");
        if (oriented == properties.end() || !oriented->is_boolean() || !oriented->get<bool>())
            return std::nullopt;

        const auto sensorWidth = positiveOf(properties, "sensorWidth");
        const auto sensorHeight = positiveOf(properties, "sensorHeight");
        const auto focalLength = positiveOf(properties, "focalLength");
        const auto pitch = numberOf(properties, "cameraPitch");
        const auto yaw = numberOf(properties, "cameraYaw");
        const auto roll = numberOf(properties, "cameraRoll");
        const auto width = positiveOf(properties, "width");
        const auto height = positiveOf(properties, "height");
        if (!sensorWidth || !sensorHeight || !focalLength || !pitch || !yaw || !roll || !width || !height)
            return std::nullopt;

        // No property is the roll about the optical axis, except in an entry that was indexed before the axis
        // was stored and has the converted angles of its make; a value that is not known is not a camera
        RollAxis rollAxis = RollAxis::Optical;
        if (const auto axis = properties.find("cameraRollAxis"); axis != properties.end())
        {
            if (!axis->is_string() || axis->get<std::string>() != ForwardRollAxisName)
                return std::nullopt;
            rollAxis = RollAxis::Forward;
        }
        else if (const auto make = properties.find("make");
                 make != properties.end() && make->is_string() &&
                 hasConvertedAnglesWithoutRollAxis(make->get<std::string>()))
            rollAxis = RollAxis::Forward;

        CameraModel model(SensorSize(*sensorWidth, *sensorHeight), Focal(*focalLength, 0.0),
                          CameraOrientation(*pitch, *yaw, *roll, rollAxis), relAltitude);
        model.setImageSize(static_cast<int>(*width), static_cast<int>(*height));
        return model;
    }

    double CameraModel::groundHeight(double gpsAltitude, double relAltitude)
    {
        return gpsAltitude != 0.0 ? gpsAltitude - relAltitude : relAltitude;
    }

    double CameraModel::relAltitudeOf(double gpsAltitude, double groundHeight)
    {
        return gpsAltitude != 0.0 ? gpsAltitude - groundHeight : groundHeight;
    }

    void CameraModel::setImageSize(int width, int height)
    {
        width_ = width;
        height_ = height;
    }

    Footprint CameraModel::footprint() const
    {
        Footprint result;
        if (!(relAltitude_ > 0.0))
        {
            result.refusal = FootprintRefusal::NoHeight;
            return result;
        }

        const Axes axes = axesOf(orientation_.rollAxis);
        const double halfWidth = 0.5 * sensorSize_.width;
        const double halfHeight = 0.5 * sensorSize_.height;
        // The corners on the sensor, in millimetres to the right of its centre and above it
        const double sensor[4][2] = {{-halfWidth, halfHeight}, {-halfWidth, -halfHeight}, {halfWidth, -halfHeight},
                                     {halfWidth, halfHeight}};

        for (int corner = 0; corner < 4; corner++)
        {
            Vector ray{};
            for (int i = 0; i < 3; i++)
                ray[i] = focal_.length * axes.optical[i] + sensor[corner][0] * axes.right[i] +
                         sensor[corner][1] * axes.up[i];
            const Vector toGround = rotate(attitude_, ray);

            // The ray meets the ground where it has gone down by the height of the camera
            if (toGround[2] / std::sqrt(dot(toGround, toGround)) < MinimumRayDown)
            {
                result.refusal = FootprintRefusal::NearHorizon;
                return result;
            }
            const double distance = relAltitude_ / toGround[2];
            result.corners[corner] = Projected2D(distance * toGround[1], distance * toGround[0]);
        }
        return result;
    }

    std::optional<ImagePosition> CameraModel::imagePosition(double east, double north) const
    {
        if (width_ <= 0 || height_ <= 0 || !(relAltitude_ > 0.0) || !std::isfinite(east) || !std::isfinite(north))
            return std::nullopt;

        // The ray from the camera to the ground point, in the frame of the camera
        const Axes axes = axesOf(orientation_.rollAxis);
        const Vector ray = rotateBack(attitude_, {north, east, relAltitude_});
        const double depth = dot(ray, axes.optical);
        if (!(depth > 0.0))
            return std::nullopt;

        // On the sensor, in millimetres to the right of its centre and above it
        const double sensorX = focal_.length * dot(ray, axes.right) / depth;
        const double sensorY = focal_.length * dot(ray, axes.up) / depth;

        // Within the sensor; a small slack keeps the corners of the footprint in the image
        constexpr double slack = 1e-9;
        if (std::abs(sensorX) > 0.5 * sensorSize_.width * (1.0 + slack) ||
            std::abs(sensorY) > 0.5 * sensorSize_.height * (1.0 + slack))
            return std::nullopt;

        return ImagePosition{width_ * (0.5 + sensorX / sensorSize_.width),
                             height_ * (0.5 - sensorY / sensorSize_.height)};
    }

}
