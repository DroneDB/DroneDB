/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#include "exif.h"
#include "camera_conventions.h"
#include "exceptions.h"
#include "stringutil.h"
#include "logger.h"
#include "timezone.h"
#include "dsmservice.h"
#include "sensor_data.h"
#include "mio.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <optional>
#include <string_view>

namespace ddb
{

    const exif::Tag *ExifParser::findExifKey(const std::string &key)
    {
        return metadata->findExif(key);
    }

    // Find the first available key, or nullptr if none exist
    const exif::Tag *ExifParser::findExifKey(const std::initializer_list<std::string> &keys)
    {
        for (auto &k : keys)
        {
            if (const auto *tag = metadata->findExif(k))
                return tag;
        }
        return nullptr;
    }

    const exif::Tag *ExifParser::findXmpKey(const std::string &key)
    {
        return metadata->findXmp(key);
    }

    // Find the first available key, or nullptr if none exist
    const exif::Tag *ExifParser::findXmpKey(const std::initializer_list<std::string> &keys)
    {
        for (auto &k : keys)
        {
            if (const auto *tag = metadata->findXmp(k))
                return tag;
        }
        return nullptr;
    }

    namespace
    {
        // Whether the whole text of the tag is a number, as the helper judged it. A tag the
        // helper did not send the value of, or sent without a component, is none.
        bool isNumber(const exif::Tag &tag)
        {
            if (tag.truncated())
                return false;
            try
            {
                return tag.componentOk();
            }
            catch (const std::out_of_range &)
            {
                return false;
            }
        }
    } // namespace

    const exif::Tag *ExifParser::findXmpNumber(const std::string &key)
    {
        const auto *tag = findXmpKey(key);
        return tag && (!metadata->xmpDamaged() || isNumber(*tag)) ? tag : nullptr;
    }

    const exif::Tag *ExifParser::findXmpNumber(const std::initializer_list<std::string> &keys)
    {
        for (auto &k : keys)
        {
            if (const auto *tag = findXmpNumber(k))
                return tag;
        }
        return nullptr;
    }

    bool ExifParser::xmpDamaged() const
    {
        return metadata->xmpDamaged();
    }

    size_t ExifParser::xmpCount() const
    {
        return metadata->xmp().size();
    }

    ImageSize ExifParser::extractImageSize()
    {
        //    auto imgWidth = findExifKey({"Exif.Photo.PixelXDimension", "Exif.Image.ImageWidth"});
        //    auto imgHeight = findExifKey({"Exif.Photo.PixelYDimension", "Exif.Image.ImageLength"});

        //    if (imgWidth && imgHeight) {
        //        return ImageSize(static_cast<int>(imgWidth->toInt64()), static_cast<int>(imgHeight->toInt64()));
        //    }

        return ImageSize(metadata->width(), metadata->height());
    }

    ImageSize ExifParser::extractVideoSize()
    {
        auto xmpWidth = findXmpKey({"Xmp.video.Width"});
        auto xmpHeight = findXmpKey({"Xmp.video.Height"});
        if (xmpWidth && xmpHeight)
        {
            try
            {
                // Convert XMP width and height to integers
                std::string widthStr = xmpWidth->toString();
                std::string heightStr = xmpHeight->toString();

                // Validate that strings contain valid integer format
                for (char c : widthStr)
                    if (!str::isDigitChar(c) && c != '-' && c != '+')
                        throw std::invalid_argument("Width is not a valid integer: " + widthStr);

                for (char c : heightStr)
                    if (!str::isDigitChar(c) && c != '-' && c != '+')
                        throw std::invalid_argument("Height is not a valid integer: " + heightStr);

                int width = std::stoi(widthStr);
                int height = std::stoi(heightStr);

                // Additional validation of reasonable values
                if (width <= 0 || height <= 0)
                    throw std::invalid_argument("Width or height is not positive");

                if (width > 100000 || height > 100000) // Arbitrary large limit
                    throw std::invalid_argument("Width or height exceeds reasonable limits");

                return ImageSize(width, height);
            }
            catch (const std::invalid_argument &ia)
            {
                LOGD << "Cannot parse XMP video width/height: " << ia.what();
                return ImageSize(0, 0);
            }
            catch (const std::out_of_range &oor)
            {
                LOGD << "XMP video width/height out of range";
                return ImageSize(0, 0);
            }
        }

        return ImageSize(0, 0);
    }

    std::string ExifParser::extractMake()
    {
        auto k = findExifKey({"Exif.Photo.LensMake", "Exif.Image.Make"});

        if (k)
        {
            return k->toString();
        }
        else
        {
            return "unknown";
        }
    }

    std::string ExifParser::extractModel()
    {
        auto k = findExifKey({"Exif.Image.Model", "Exif.Photo.LensModel"});

        if (k)
        {
            return k->toString();
        }
        else
        {
            return "unknown";
        }
    }

    // Extract "${make} ${model}" lowercase
    std::string ExifParser::extractSensor()
    {
        std::string make = extractMake();
        std::string model = extractModel();
        str::toLower(make);
        str::toLower(model);

        if (make != "unknown")
        {
            size_t pos = std::string::npos;

            // Remove duplicate make string from model (if any)
            while ((pos = model.find(make)) != std::string::npos)
            {
                model.erase(pos, make.length());
            }
        }

        str::trim(make);
        str::trim(model);

        return make + " " + model;
    }

    bool ExifParser::computeFocal(Focal &f)
    {
        SensorSize r;

        if (extractSensorSize(r))
        {
            double sensorWidth = r.width;
            auto focal35 = findExifKey("Exif.Photo.FocalLengthIn35mmFilm");
            auto focal = findExifKey("Exif.Photo.FocalLength");

            if (focal35 && focal35->toFloat() > 0)
            {
                f.length35 = static_cast<double>(focal35->toFloat());
                f.length = (f.length35 / 36.0) * sensorWidth;
            }
            else if (focal && focal->toFloat() > 0)
            {
                f.length = static_cast<double>(focal->toFloat());
                f.length35 = (36.0 * f.length) / sensorWidth;
            }

            return true;
        }

        return false;
    }

    // Extracts sensor sizes (in mm). Returns 0 on failure
    bool ExifParser::extractSensorSize(SensorSize &r)
    {
        auto fUnit = findExifKey("Exif.Photo.FocalPlaneResolutionUnit");
        auto fXRes = findExifKey("Exif.Photo.FocalPlaneXResolution");
        auto fYRes = findExifKey("Exif.Photo.FocalPlaneYResolution");

        if (fUnit && fXRes && fYRes)
        {
            long resolutionUnit = fUnit->toInt64();
            double mmPerUnit = getMmPerUnit(resolutionUnit);
            if (mmPerUnit != 0.0)
            {
                auto imsize = extractImageSize();

                double xUnitsPerPixel = 1.0 / static_cast<double>(fXRes->toFloat());
                r.width = imsize.width * xUnitsPerPixel * mmPerUnit;

                double yUnitsPerPixel = 1.0 / static_cast<double>(fYRes->toFloat());
                r.height = imsize.height * yUnitsPerPixel * mmPerUnit;

                return true; // Good, exit here
            }
        }

        // If we reached this point, we fallback to database lookup
        std::string sensor = extractSensor();
        if (SensorData::contains(sensor))
        {
            r.width = SensorData::getFocal(sensor);

            // TODO: is this the best way?
            auto imsize = extractImageSize();
            r.height = (r.width / imsize.width) * imsize.height;
            return true;
        }

        return false;
    }

    // Length of resolution unit in millimiters
    // https://www.sno.phy.queensu.ca/~phil/exiftool/TagNames/EXIF.html
    double ExifParser::getMmPerUnit(long resolutionUnit)
    {
        if (resolutionUnit == 2)
        {
            return 25.4; // mm in 1 inch
        }
        else if (resolutionUnit == 3)
        {
            return 10.0; //  mm in 1 cm
        }
        else if (resolutionUnit == 4)
        {
            return 1.0; // mm in 1 mm
        }
        else if (resolutionUnit == 5)
        {
            return 0.001; // mm in 1 um
        }
        else
        {
            LOGE << "Unknown EXIF resolution unit: " << resolutionUnit;
            return 0.0;
        }
    }

    // A position as an XMP video writes it, "[+-]lat[+-]lon[+-]alt" (+46.839139-91.999828+25.700);
    // false unless it has at least a latitude and a longitude
    static bool parseVideoGpsCoordinates(std::string gps, GeoLocation &geo)
    {
        // Xmp.video.GPSCoordinates +46.839139-91.999828+25.700
        // [+-]lat[+-]lon[+-]alt
        if (gps.length() < 1)
        {
            LOGD << "Invalid GPS coordinates (empty)";
            return false;
        }
        if (gps[0] != '+' && gps[0] != '-')
        {
            LOGD << "Invalid GPS coordinates (" << gps << " doesn't start with +-)";
            return false;
        }

        int component = 0;
        std::string buf = "";
        buf += gps[0];
        gps = gps + "$";

        for (unsigned long i = 1; i < gps.length(); i++)
        {
            if (str::isDigitChar(gps[i]) || gps[i] == ',' || gps[i] == '.')
            {
                buf += gps[i];
            }
            else if (gps[i] == '+' || gps[i] == '-' || gps[i] == '$')
            {
                try
                {
                    double val = std::stod(buf);
                    if (component == 0)
                    {
                        geo.latitude = val;
                    }
                    else if (component == 1)
                    {
                        geo.longitude = val;
                    }
                    else if (component == 2)
                    {
                        geo.altitude = val;
                    }
                    else
                    {
                        LOGD << "Ignoring additional GPS coordinates " << gps;
                    }
                }
                catch (const std::invalid_argument &ia)
                {
                    LOGD << "Cannot parse GPS coordinates " << gps;
                    return false;
                }

                component++;
                buf = gps[i];
            }
        }

        LOGD << "Parsed " << component << " GPS components";

        return component >= 2;
    }

    // The position of the EXIF GPS tags, refined by the XMP tags of DJI where they have more digits;
    // false when the EXIF has no latitude and longitude
    bool ExifParser::extractExifGeo(GeoLocation &geo)
    {
        auto latitude = findExifKey({"Exif.GPSInfo.GPSLatitude"});
        auto latitudeRef = findExifKey({"Exif.GPSInfo.GPSLatitudeRef"});
        auto longitude = findExifKey({"Exif.GPSInfo.GPSLongitude"});
        auto longitudeRef = findExifKey({"Exif.GPSInfo.GPSLongitudeRef"});

        if (!latitude || !longitude)
            return false;

        geo.latitude = geoToDecimal(latitude, latitudeRef);
        geo.longitude = geoToDecimal(longitude, longitudeRef);

        auto altitude = findExifKey({"Exif.GPSInfo.GPSAltitude"});
        if (altitude)
        {
            geo.altitude = evalFrac(altitude->toRational());

            auto altitudeRef = findExifKey({"Exif.GPSInfo.GPSAltitudeRef"});
            if (altitudeRef)
            {
                geo.altitude *= altitudeRef->toInt64() == 1 ? -1 : 1;
            }
        }

        auto xmpAltitude = findXmpNumber("Xmp.drone-dji.AbsoluteAltitude");
        if (xmpAltitude)
        {
            geo.altitude = static_cast<double>(xmpAltitude->toFloat());
        }

        // Use DJI's XMP tags for lat/lon, if available
        // certain models (e.g. Mavic Air) do not have sufficient
        // precision in the EXIF coordinates. In a damaged packet one of them alone would put the
        // photo at a place that is neither the EXIF one nor the XMP one: both or none
        auto xmpLatitude = findXmpNumber("Xmp.drone-dji.Latitude");
        auto xmpLongitude = findXmpNumber("Xmp.drone-dji.Longitude");
        if (xmpDamaged() && !(xmpLatitude && xmpLongitude))
            xmpLatitude = xmpLongitude = nullptr;
        if (xmpLatitude)
        {
            geo.latitude = xmpLatitude->toFloat();
        }
        if (xmpLongitude)
        {
            geo.longitude = xmpLongitude->toFloat();
        }

        return true;
    }

    // The position of the DJI XMP tags alone (some models only write XMP); false without them
    bool ExifParser::extractDjiXmpGeo(GeoLocation &geo)
    {
        auto xmpLat = findXmpNumber("Xmp.drone-dji.Latitude");
        auto xmpLon = findXmpNumber("Xmp.drone-dji.Longitude");
        if (!xmpLat || !xmpLon)
            return false;

        geo.latitude = static_cast<double>(xmpLat->toFloat());
        geo.longitude = static_cast<double>(xmpLon->toFloat());

        auto xmpAlt = findXmpNumber("Xmp.drone-dji.AbsoluteAltitude");
        if (xmpAlt)
            geo.altitude = static_cast<double>(xmpAlt->toFloat());

        return true;
    }

    // Extract geolocation information
    bool ExifParser::extractGeo(GeoLocation &geo)
    {
        if (extractExifGeo(geo) || extractDjiXmpGeo(geo))
            return true;

        auto gpsCoordinates = findXmpKey({"Xmp.video.GPSCoordinates"});
        if (gpsCoordinates)
            return parseVideoGpsCoordinates(gpsCoordinates->toString(), geo);

        return false;
    }

    bool ExifParser::extractRelAltitude(double &relAltitude)
    {
        // Some drones have a value for relative altitude
        auto k = findXmpNumber("Xmp.drone-dji.RelativeAltitude");
        if (k)
        {
            relAltitude = static_cast<double>(k->toFloat());
            return true;
        }

        // A damaged packet gives no height of its own: the estimate from the altitude above sea
        // level and the terrain would put a footprint of the wrong size on the map
        if (xmpDamaged())
        {
            relAltitude = 0.0;
            return false;
        }

        // For others, we lookup an estimate from a world DSM source
        GeoLocation geo;
        if (extractGeo(geo) && geo.altitude > 0)
        {
            relAltitude = geo.altitude - static_cast<double>(DSMService::get()->getAltitude(geo.latitude, geo.longitude));
            return true;
        }

        relAltitude = 0.0;
        return false; // Not available
    }

    // Converts a geotag location to decimal degrees
    inline double ExifParser::geoToDecimal(const exif::Tag *geoTag, const exif::Tag *geoRefTag)
    {
        if (!geoTag)
            return 0.0;

        // N/S, W/E
        double sign = 1.0;
        if (geoRefTag)
        {
            std::string ref = geoRefTag->toString();
            str::toUpper(ref);
            if (ref == "S" || ref == "W")
                sign = -1.0;
        }

        //    LOGD << geoTag->toRational(0).first << "/" << geoTag->toRational(0).second << " "
        //         << geoTag->toRational(1).first << "/" << geoTag->toRational(1).second << " "
        //         << geoTag->toRational(2).first << "/" << geoTag->toRational(2).second;

        double degrees = evalFrac(geoTag->toRational(0));
        double minutes = evalFrac(geoTag->toRational(1));
        double seconds = evalFrac(geoTag->toRational(2));

        return sign * (degrees + minutes / 60.0 + seconds / 3600.0);
    }

    // Evaluates a rational
    double ExifParser::evalFrac(const exif::Rational &rational)
    {
        if (rational.second == 0)
            return 0.0;
        return static_cast<double>(rational.first) / static_cast<double>(rational.second);
    }

    // Helper: parse SubSecTime string into milliseconds
    double ExifParser::parseSubSec(const exif::Tag *subsec)
    {
        if (!subsec || subsec->count() == 0)
            return 0.0;

        double ss = static_cast<double>(subsec->toInt64());
        size_t numDigits = subsec->toString().length();

        // ."1" --> "100"
        // ."12" --> "120"
        // ."12345" --> "123.45"
        if (numDigits == 0)
            return 0.0;
        else if (numDigits == 1)
            return ss * 100.0;
        else if (numDigits == 2)
            return ss * 10.0;
        else if (numDigits == 3)
            return ss;
        else
            return ss / static_cast<double>(pow(10, numDigits - 3));
    }

    namespace
    {
        // A UTC offset as "+HH:MM", "-HH:MM" or "+HHMM", in seconds
        bool parseUtcOffset(const std::string &s, int &offsetSeconds)
        {
            if (s.length() < 5) // Minimum: "+HH:MM" is 6 chars, but some write "+HHMM"
                return false;

            int sign = 1;
            if (s[0] == '-')
                sign = -1;
            else if (s[0] != '+')
                return false;

            int hours = 0, minutes = 0;
            // Try "+HH:MM" format first, then "+HHMM"
            if (sscanf(s.c_str(), "%*c%d:%d", &hours, &minutes) == 2 ||
                sscanf(s.c_str(), "%*c%2d%2d", &hours, &minutes) == 2)
            {
                offsetSeconds = sign * (hours * 3600 + minutes * 60);
                return true;
            }

            return false;
        }
    } // namespace

    // Helper: parse OffsetTime string (e.g. "+02:00", "-05:30") into a UTC offset in seconds
    bool ExifParser::parseOffsetTime(const exif::Tag *offset, int &offsetSeconds)
    {
        return offset && parseUtcOffset(offset->toString(), offsetSeconds);
    }

    namespace
    {
        // The EXIF date/time tags of an image, with the SubSecTime and OffsetTime that belong to each
        struct DateTimeTriple
        {
            const char *dateTimeKey;
            const char *subSecKey;
            const char *offsetKey;
        };

        const DateTimeTriple dateTimeTriples[] = {
            {"Exif.Photo.DateTimeOriginal",  "Exif.Photo.SubSecTimeOriginal",  "Exif.Photo.OffsetTimeOriginal"},
            {"Exif.Photo.DateTimeDigitized", "Exif.Photo.SubSecTimeDigitized", "Exif.Photo.OffsetTimeDigitized"},
            {"Exif.Image.DateTime",          "Exif.Photo.SubSecTime",          "Exif.Photo.OffsetTime"}
        };

        // "YYYY:MM:DD HH:MM:SS", the format of the EXIF date/time tags
        std::optional<cctz::civil_second> parseExifDateTime(const std::string &text)
        {
            int year, month, day, hour, minute, second;
            if (sscanf(text.c_str(), "%d:%d:%d %d:%d:%d", &year, &month, &day, &hour, &minute, &second) != 6)
                return std::nullopt;
            return cctz::civil_second(year, month, day, hour, minute, second);
        }

        // A camera that has no clock writes 1970-01-01 (the epoch) or a date before it: that is not
        // the date of a capture. The date is the one the camera wrote, whatever its zone.
        bool isCaptureDate(const cctz::civil_second &written)
        {
            return cctz::civil_day(written) > cctz::civil_day(1970, 1, 1);
        }

        // A date and time as the camera wrote it, and the part of a second of the SubSecTime tag in
        // milliseconds
        struct WrittenTime
        {
            cctz::civil_second civil;
            double msecs = 0.0;
        };

        // The first EXIF date and time that is a date of a capture: the next one is tried when a tag is
        // not a date and time, or the camera had no clock
        std::optional<WrittenTime> firstExifTime(ExifParser &parser)
        {
            for (const auto &t : dateTimeTriples)
            {
                const auto *time = parser.findExifKey(t.dateTimeKey);
                if (!time)
                    continue;

                const auto local = parseExifDateTime(time->toString());
                if (!local)
                {
                    LOGD << "Invalid date/time format: " << time->toString();
                    continue;
                }
                if (!isCaptureDate(*local))
                {
                    LOGD << "Ignoring the date of " << t.dateTimeKey << ": " << time->toString();
                    continue;
                }
                return WrittenTime{*local, parser.parseSubSec(parser.findExifKey(t.subSecKey))};
            }
            return std::nullopt;
        }

        // An XMP date and time, "YYYY-MM-DDTHH:MM:SS" with a fraction of a second and a zone ("Z",
        // "+HH:MM") when there are any
        struct XmpDateTime
        {
            WrittenTime written;
            std::optional<int> offsetSeconds;
        };

        // Whether the text has the shape: '0' is a digit, '+' a sign, 'T' a 'T' or a space, and any
        // other character is itself
        bool hasShape(std::string_view text, std::string_view shape)
        {
            return std::equal(text.begin(), text.end(), shape.begin(), shape.end(), [](char c, char s) {
                switch (s)
                {
                case '0': return str::isDigitChar(c);
                case '+': return c == '+' || c == '-';
                case 'T': return c == 'T' || c == ' ';
                default: return c == s;
                }
            });
        }

        // Whether the text is a UTC offset that a place on Earth can have, "+HH:MM" or "+HHMM"
        bool isWholeUtcOffset(std::string_view text)
        {
            if (!hasShape(text, "+00:00") && !hasShape(text, "+0000"))
                return false;
            const auto twoDigits = [text](size_t pos) { return (text[pos] - '0') * 10 + (text[pos + 1] - '0'); };
            const int hours = twoDigits(1), minutes = twoDigits(text.size() - 2);
            return minutes <= 59 && hours * 60 + minutes <= 14 * 60;
        }

        // Whether the whole text is an XMP date and time, with nothing after the fraction and the zone
        bool isWholeXmpDateTime(std::string_view text)
        {
            constexpr std::string_view dateTime = "0000-00-00T00:00:00";
            if (!hasShape(text.substr(0, dateTime.size()), dateTime))
                return false;
            std::string_view rest = text.substr(dateTime.size());
            if (!rest.empty() && rest[0] == '.')
            {
                size_t end = 1;
                while (end < rest.size() && str::isDigitChar(rest[end]))
                    end++;
                if (end == 1)
                    return false;
                rest = rest.substr(end);
            }
            return rest.empty() || rest == "Z" || isWholeUtcOffset(rest);
        }

        // Text after the part that is read is ignored, unless `wholeText`: then the text is a date
        // and time as a whole, with every number in its range, or none
        std::optional<XmpDateTime> parseXmpDateTime(const std::string &text, bool wholeText)
        {
            if (wholeText && !isWholeXmpDateTime(text))
                return std::nullopt;

            int year, month, day, hour, minute, second, length = 0;
            if (sscanf(text.c_str(), "%d-%d-%d%*1[T ]%d:%d:%d%n", &year, &month, &day, &hour, &minute, &second,
                       &length) != 6 ||
                length <= 0)
                return std::nullopt;

            XmpDateTime result;
            const cctz::civil_second civil(year, month, day, hour, minute, second);
            // A number out of its range moves the others: 25:00 is 01:00 of the next day
            if (wholeText && (civil.month() != month || civil.day() != day || civil.hour() != hour ||
                              civil.minute() != minute || civil.second() != second))
                return std::nullopt;
            result.written.civil = civil;

            std::string rest = text.substr(static_cast<size_t>(length));
            if (!rest.empty() && rest[0] == '.')
            {
                size_t digits = 1;
                while (digits < rest.size() && str::isDigitChar(rest[digits]))
                    digits++;
                if (digits > 1)
                    result.written.msecs = std::floor(std::stod("0" + rest.substr(0, digits)) * 1000.0);
                rest = rest.substr(digits);
            }

            int offset = 0;
            if (rest == "Z")
                result.offsetSeconds = 0;
            else if (parseUtcOffset(rest, offset))
                result.offsetSeconds = offset;
            return result;
        }

        // The date and time of an XMP tag; nothing without the tag, or when it holds none. Every capture
        // time that comes from an XMP date goes through it. In a damaged packet the text can be wrong
        // or cut short: one that is not a date and time as a whole is handled as absent, so that it
        // does not replace a good EXIF time.
        std::optional<XmpDateTime> findXmpDateTime(ExifParser &parser, const std::string &key)
        {
            const auto *tag = parser.findXmpKey(key);
            return tag ? parseXmpDateTime(tag->toString(), parser.xmpDamaged()) : std::nullopt;
        }
    } // namespace

    // Priority 0: XMP video timestamps (Mac epoch)
    std::optional<double> ExifParser::captureTimeFromXmpVideo()
    {
        auto xmpDate = findXmpNumber({"Xmp.video.DateUTC", "Xmp.video.MediaCreateDate"});
        if (!xmpDate)
            return std::nullopt;

        try
        {
            // Number of seconds between Jan 1st 1904 and Jan 1st 1970
            const long TO_UNIX_EPOCH = 2082844800;
            const long d = xmpDate->toInt64();
            double captureTime = (d - TO_UNIX_EPOCH) * 1000.0;
            const auto written = cctz::convert(cctz::time_point<cctz::seconds>(cctz::seconds(d - TO_UNIX_EPOCH)), cctz::utc_time_zone());
            if (captureTime > 0 && isCaptureDate(written))
            {
                return captureTime;
            }
            else
            {
                LOGD << "Cannot use XMP capture time (negative?)";
            }
        }
        catch (const std::invalid_argument &ia)
        {
            LOGD << "Cannot parse XMP capture time " << xmpDate->toString();
        }
        return std::nullopt;
    }

    // Priority 1: GPS DateStamp + TimeStamp (always UTC, most accurate)
    std::optional<double> ExifParser::captureTimeFromGpsStamp()
    {
        auto datestamp = findExifKey("Exif.GPSInfo.GPSDateStamp");
        auto timestamp = findExifKey("Exif.GPSInfo.GPSTimeStamp");
        if (!datestamp || !timestamp)
            return std::nullopt;

        // "YYYY:MM:DD", or "YYYYMMDD" as some cameras write it
        int year, month, day;
        const std::string &dateText = datestamp->toString();
        const bool compact = dateText.size() == 8 && std::all_of(dateText.begin(), dateText.end(), str::isDigitChar);
        if (compact)
        {
            year = std::stoi(dateText.substr(0, 4));
            month = std::stoi(dateText.substr(4, 2));
            day = std::stoi(dateText.substr(6, 2));
        }
        else if (sscanf(dateText.c_str(), "%d:%d:%d", &year, &month, &day) != 3)
        {
            LOGD << "Invalid GPS date stamp: " << dateText;
            return std::nullopt;
        }
        if (!isCaptureDate(cctz::civil_second(year, month, day, 0, 0, 0)))
        {
            LOGD << "Ignoring the GPS date stamp: " << dateText;
            return std::nullopt;
        }

        double hours, minutes, seconds;
        try
        {
            hours = evalFrac(timestamp->toRational(0));
            minutes = evalFrac(timestamp->toRational(1));
            seconds = evalFrac(timestamp->toRational(2));
        }
        catch (const std::out_of_range &)
        {
            LOGD << "Ignoring the GPS time stamp, it is not three numbers: " << timestamp->toString();
            return std::nullopt;
        }

        int h = static_cast<int>(hours);
        int m = static_cast<int>(minutes);
        int s = static_cast<int>(seconds);
        double msecs = (seconds - s) * 1000.0;

        cctz::time_zone utc = cctz::utc_time_zone();
        LOGD << "Using GPS timestamp as capture time (UTC)";
        return Timezone::getUTCEpoch(cctz::civil_second(year, month, day, h, m, s), msecs, utc);
    }

    // Priority 2: the UTC time of the exposure that DJI cameras write when they have no GPS time
    std::optional<double> ExifParser::captureTimeFromUtcAtExposure()
    {
        // An empty value, or a date of a camera with no clock, is no time
        const auto exposure = findXmpDateTime(*this, "Xmp.drone-dji.UTCAtExposure");
        if (!exposure || !isCaptureDate(exposure->written.civil))
            return std::nullopt;

        // UTC, unless the camera says that it is not
        const double offset = exposure->offsetSeconds.value_or(0) * 1000.0;
        LOGD << "Using UTCAtExposure as capture time";
        return Timezone::getUTCEpoch(exposure->written.civil, exposure->written.msecs, cctz::utc_time_zone()) - offset;
    }

    // Priority 3: the first DateTime EXIF tag that has an OffsetTime (the most accurate after GPS)
    std::optional<double> ExifParser::captureTimeFromOffsetTime()
    {
        for (const auto &t : dateTimeTriples)
        {
            auto time = findExifKey(t.dateTimeKey);
            if (!time)
                continue;

            auto offset = findExifKey(t.offsetKey);
            int offsetSecs = 0;
            if (!parseOffsetTime(offset, offsetSecs))
                continue; // No valid offset - skip in this pass

            const auto local = parseExifDateTime(time->toString());
            if (!local || !isCaptureDate(*local))
                continue;

            double msecs = parseSubSec(findExifKey(t.subSecKey));

            // DateTime is in local time; apply offset to convert to UTC
            // OffsetTime "+02:00" means local = UTC + 2h, so UTC = local - offset
            cctz::time_zone utc = cctz::utc_time_zone();
            double result = Timezone::getUTCEpoch(*local, msecs, utc);
            result -= offsetSecs * 1000.0;

            LOGD << "Using DateTime+OffsetTime as capture time";
            return result;
        }
        return std::nullopt;
    }

    // Priority 4: the EXIF date and time in the zone of Xmp.xmp.CreateDate, when the camera wrote a zone
    // there and the two dates are the same time: an editor can write another CreateDate, and then its
    // zone says nothing about the EXIF time. The fraction of the second of CreateDate is not compared:
    // the two are whole seconds apart or less.
    std::optional<double> ExifParser::captureTimeFromCreateDateZone()
    {
        const auto created = findXmpDateTime(*this, "Xmp.xmp.CreateDate");
        if (!created || !created->offsetSeconds || !isCaptureDate(created->written.civil))
            return std::nullopt;

        const auto exif = firstExifTime(*this);
        constexpr int maxDifferenceSeconds = 2;
        if (!exif || std::abs(created->written.civil - exif->civil) > maxDifferenceSeconds)
            return std::nullopt;

        LOGD << "Using DateTime+CreateDate zone as capture time";
        return Timezone::getUTCEpoch(exif->civil, exif->msecs, cctz::utc_time_zone()) - *created->offsetSeconds * 1000.0;
    }

    // Priority 5: the EXIF date and time of a make whose cameras write it in UTC
    std::optional<double> ExifParser::captureTimeFromUtcMake()
    {
        if (!writesUtcCaptureTime(extractMake()))
            return std::nullopt;

        const auto exif = firstExifTime(*this);
        if (!exif)
            return std::nullopt;

        LOGD << "Using DateTime as UTC capture time (the camera writes UTC)";
        return Timezone::getUTCEpoch(exif->civil, exif->msecs, cctz::utc_time_zone());
    }

    // Priority 6 and 7: the first DateTime EXIF tag, in the timezone of the geolocation, or in UTC
    // without one
    std::optional<double> ExifParser::captureTimeFromGeoTimezone()
    {
        const auto exif = firstExifTime(*this);
        if (!exif)
            return std::nullopt;

        cctz::time_zone tz = cctz::utc_time_zone();

        // Attempt to use geolocation information to
        // find the proper timezone and adjust the timestamp
        GeoLocation geo;
        if (extractGeo(geo))
        {
            tz = Timezone::lookupTimezone(geo.latitude, geo.longitude);
            LOGD << "Using DateTime+GeoTZ as capture time";
        }
        else
        {
            LOGD << "No geolocation for timezone lookup, assuming UTC";
        }

        return Timezone::getUTCEpoch(exif->civil, exif->msecs, tz);
    }

    // Extracts the best available capture timestamp (milliseconds from Jan 1st 1970 UTC).
    //
    // Priority cascade (inspired by OpenSfM):
    //   0. XMP video epoch (DateUTC / MediaCreateDate) - for video files
    //   1. GPS DateStamp + TimeStamp - always UTC, highest accuracy
    //   2. Xmp.drone-dji.UTCAtExposure - UTC, for DJI cameras that have no GPS time
    //   3. DateTime EXIF + OffsetTime - explicit timezone offset, accurate UTC conversion
    //   4. DateTime EXIF + the zone of Xmp.xmp.CreateDate - when it is the same time
    //   5. DateTime EXIF as UTC - for the makes that write UTC (camera_conventions.h)
    //   6. DateTime EXIF + geo-timezone lookup - fallback using geolocation
    //   7. DateTime EXIF naive (assume UTC) - last resort
    // A source whose date is 1970-01-01 or before is skipped (a camera with no clock).
    double ExifParser::extractCaptureTime()
    {
        if (const auto time = captureTimeFromXmpVideo())
            return *time;
        if (const auto time = captureTimeFromGpsStamp())
            return *time;
        if (const auto time = captureTimeFromUtcAtExposure())
            return *time;
        if (const auto time = captureTimeFromOffsetTime())
            return *time;
        if (const auto time = captureTimeFromCreateDateZone())
            return *time;
        if (const auto time = captureTimeFromUtcMake())
            return *time;
        return captureTimeFromGeoTimezone().value_or(0.0);
    }

    int ExifParser::extractImageOrientation()
    {
        auto k = findExifKey({"Exif.Image.Orientation"});
        if (k)
        {
            return static_cast<int>(k->toInt64());
        }

        return 1;
    }

    bool ExifParser::extractCameraOrientation(CameraOrientation &cameraOri)
    {
        // The pitch of the gimbal is used whenever the image has it. The roll is the one of the source of the
        // pitch, or of the other source when that one has none
        const std::string gimbalRoll = "Xmp.drone-dji.GimbalRollDegree", cameraRoll = "Xmp.Camera.Roll";
        const exif::Tag *pk = nullptr, *rk = nullptr, *yk = nullptr;
        if (xmpDamaged())
        {
            // The tags of a damaged packet are the ones that survived: the three angles count only
            // when all of them come from one source (the gimbal first, then the camera), and the
            // yaw of the flight is no yaw of the camera
            const std::array<std::array<std::string, 3>, 2> sources{{
                {"Xmp.drone-dji.GimbalPitchDegree", gimbalRoll, "Xmp.drone-dji.GimbalYawDegree"},
                {"Xmp.Camera.Pitch", cameraRoll, "Xmp.Camera.Yaw"}}};
            for (const auto &source : sources)
            {
                const auto *pitchTag = findXmpNumber(source[0]);
                const auto *rollTag = findXmpNumber(source[1]);
                const auto *yawTag = findXmpNumber(source[2]);
                if (pitchTag && rollTag && yawTag)
                {
                    pk = pitchTag;
                    rk = rollTag;
                    yk = yawTag;
                    break;
                }
            }
        }
        else
        {
            const auto *gimbalPitch = findXmpKey("Xmp.drone-dji.GimbalPitchDegree");
            pk = gimbalPitch ? gimbalPitch : findXmpKey("Xmp.Camera.Pitch");
            rk = gimbalPitch ? findXmpKey({gimbalRoll, cameraRoll}) : findXmpKey({cameraRoll, gimbalRoll});
            yk = findXmpKey({"Xmp.drone-dji.GimbalYawDegree", "Xmp.drone-dji.FlightYawDegree", "Xmp.Camera.Yaw"});
        }

        if (!pk || !yk || !rk)
        {
            cameraOri.pitch = -90;
            cameraOri.yaw = 0;
            cameraOri.roll = 0;
            cameraOri.rollAxis = RollAxis::Optical;
            return false;
        }

        // The angles of the body convention are converted to the ones of the gimbal (the nadir is -90, a
        // roll to the right is positive); the axis of the roll says that they were
        const std::string make = extractMake();
        const bool pitchOfBody = angleConventionOf(pk->key(), make) == AngleConvention::Body;
        const bool rollOfBody = angleConventionOf(rk->key(), make) == AngleConvention::Body;
        const double pitch = static_cast<double>(pk->toFloat());
        const double roll = static_cast<double>(rk->toFloat());
        cameraOri.pitch = pitchOfBody ? pitch - 90.0 : pitch;
        cameraOri.yaw = static_cast<double>(yk->toFloat());
        cameraOri.roll = rollOfBody ? 0.0 - roll : roll;
        cameraOri.rollAxis = pitchOfBody ? RollAxis::Forward : RollAxis::Optical;

        return true;
    }

    namespace
    {
        // Whether a tag holds more than one value: a sequence or a bag with several items, or a text with
        // commas between them ("Red,Green,Blue")
        bool hasSeveralValues(const exif::Tag &tag)
        {
            const std::string &type = tag.typeName();
            if ((type == "XmpSeq" || type == "XmpBag" || type == "XmpAlt") && tag.count() > 1)
                return true;
            return tag.toString().find(',') != std::string::npos;
        }
    } // namespace

    CameraBand ExifParser::extractBand()
    {
        CameraBand band;

        // An image of several bands (a merged raster) names each of them: none is its band
        const auto *name = findXmpKey("Xmp.Camera.BandName");
        if (name && hasSeveralValues(*name))
            return band;

        if (name)
        {
            const std::string text = str::trimCopy(name->toString());
            if (!text.empty())
                band.name = text;
        }

        const auto *wavelength = findXmpNumber("Xmp.Camera.CentralWavelength");
        if (wavelength && !hasSeveralValues(*wavelength))
        {
            // Text that is not a number is no wavelength
            const std::string text = str::trimCopy(wavelength->toString());
            try
            {
                const double value = std::stod(text);
                if (std::isfinite(value) && value > 0.0)
                    band.centralWavelength = value;
            }
            catch (const std::invalid_argument &)
            {
                LOGD << "Cannot parse the central wavelength: " << text;
            }
            catch (const std::out_of_range &)
            {
                LOGD << "The central wavelength is out of range: " << text;
            }
        }
        return band;
    }

    bool ExifParser::extractFlightSpeed(FlightSpeed &speed)
    {
        // Priority 1: DJI XMP proprietary tags (3D vector components)
        auto xk = findXmpNumber({"Xmp.drone-dji.FlightXSpeed"});
        auto yk = findXmpNumber({"Xmp.drone-dji.FlightYSpeed"});
        auto zk = findXmpNumber({"Xmp.drone-dji.FlightZSpeed"});

        if (xk && yk && zk)
        {
            speed.x = static_cast<double>(xk->toFloat());
            speed.y = static_cast<double>(yk->toFloat());
            speed.z = static_cast<double>(zk->toFloat());
            return true;
        }

        // Priority 2: EXIF standard GPS speed (scalar only)
        auto gpsSpeed = findExifKey("Exif.GPSInfo.GPSSpeed");
        if (gpsSpeed)
        {
            double speedVal = evalFrac(gpsSpeed->toRational());

            auto gpsSpeedRef = findExifKey("Exif.GPSInfo.GPSSpeedRef");
            std::string ref = "K"; // Default: km/h
            if (gpsSpeedRef)
                ref = gpsSpeedRef->toString();

            // Convert to m/s
            double speedMs;
            if (ref == "K")
                speedMs = speedVal / 3.6;
            else if (ref == "M")
                speedMs = speedVal / 2.237;
            else if (ref == "N")
                speedMs = speedVal / 1.944;
            else
                speedMs = speedVal / 3.6; // Fallback km/h

            // Scalar speed: store as horizontal magnitude (x=speed, y=0, z=0)
            speed.x = speedMs;
            speed.y = 0;
            speed.z = 0;
            return true;
        }

        return false;
    }

    bool ExifParser::extractGpsAccuracy(GpsAccuracy &accuracy)
    {
        bool found = false;

        // Priority 1: XMP Camera namespace tags (senseFly/Parrot/MicaSense)
        auto xyAcc = findXmpNumber({"Xmp.Camera.GPSXYAccuracy"});
        auto zAcc = findXmpNumber({"Xmp.Camera.GPSZAccuracy"});

        if (xyAcc)
        {
            accuracy.xyAccuracy = static_cast<double>(xyAcc->toFloat());
            found = true;
        }
        if (zAcc)
        {
            accuracy.zAccuracy = static_cast<double>(zAcc->toFloat());
            found = true;
        }

        if (found) return true;

        // Priority 2: DJI RTK XMP tags
        auto rtkLon = findXmpNumber({"Xmp.drone-dji.RtkStdLon"});
        auto rtkLat = findXmpNumber({"Xmp.drone-dji.RtkStdLat"});
        auto rtkHgt = findXmpNumber({"Xmp.drone-dji.RtkStdHgt"});

        if (rtkLon && rtkLat)
        {
            double lon = static_cast<double>(rtkLon->toFloat());
            double lat = static_cast<double>(rtkLat->toFloat());
            accuracy.xyAccuracy = std::sqrt(lon * lon + lat * lat);
            found = true;
        }
        if (rtkHgt)
        {
            accuracy.zAccuracy = static_cast<double>(rtkHgt->toFloat());
            found = true;
        }

        if (found) return true;

        // Priority 3: EXIF standard tags
        auto hPosError = findExifKey("Exif.GPSInfo.GPSHPositioningError");
        if (hPosError)
        {
            accuracy.xyAccuracy = evalFrac(hPosError->toRational());
            found = true;
        }

        auto gpsDop = findExifKey("Exif.GPSInfo.GPSDOP");
        if (gpsDop)
        {
            accuracy.dop = evalFrac(gpsDop->toRational());
            found = true;
        }

        return found;
    }

    bool ExifParser::extractGpsDirection(GpsDirection &direction)
    {
        auto imgDir = findExifKey("Exif.GPSInfo.GPSImgDirection");
        if (imgDir)
        {
            direction.imgDirection = evalFrac(imgDir->toRational());

            // Check reference: T = true north (default), M = magnetic north
            auto imgDirRef = findExifKey("Exif.GPSInfo.GPSImgDirectionRef");
            direction.imgDirectionRef = "T";
            if (imgDirRef)
                direction.imgDirectionRef = imgDirRef->toString();

            direction.hasImgDirection = true;
        }

        auto track = findExifKey("Exif.GPSInfo.GPSTrack");
        if (track)
        {
            direction.track = evalFrac(track->toRational());

            // Check reference: T = true north (default), M = magnetic north
            auto trackRef = findExifKey("Exif.GPSInfo.GPSTrackRef");
            direction.trackRef = "T";
            if (trackRef)
                direction.trackRef = trackRef->toString();

            direction.hasTrack = true;
        }

        return direction.hasData();
    }

    bool ExifParser::extractPanoramaInfo(PanoramaInfo &info)
    {
        auto imSize = extractImageSize();

        // Defaults
        info.projectionType = "equirectangular";
        info.croppedWidth = imSize.width;
        info.croppedHeight = imSize.height;
        info.croppedX = 0;
        info.croppedY = 0;
        info.poseHeading = 0.0f;
        info.posePitch = 0.0f;
        info.poseRoll = 0.0f;

        auto projectionType = findXmpKey({"Xmp.GPano.ProjectionType"});
        auto croppedWidth = findXmpNumber({"Xmp.GPano.CroppedAreaImageWidthPixels"});
        auto croppedHeight = findXmpNumber({"Xmp.GPano.CroppedAreaImageHeightPixels"});
        auto croppedX = findXmpNumber({"Xmp.GPano.CroppedAreaLeftPixels"});
        auto croppedY = findXmpNumber({"Xmp.GPano.CroppedAreaTopPixels"});
        auto poseHeading = findXmpNumber({"Xmp.GPano.PoseHeadingDegrees"});
        auto posePitch = findXmpNumber({"Xmp.GPano.PosePitchDegrees"});
        auto poseRoll = findXmpNumber({"Xmp.GPano.PoseRollDegrees"});

        if (projectionType)
            info.projectionType = projectionType->toString();
        if (croppedWidth && croppedHeight)
        {
            info.croppedWidth = croppedWidth->toInt64();
            info.croppedHeight = croppedHeight->toInt64();
        }
        if (croppedX)
            info.croppedX = croppedX->toInt64();
        if (croppedY)
            info.croppedY = croppedY->toInt64();
        if (poseHeading)
            info.poseHeading = poseHeading->toFloat();
        if (posePitch)
            info.posePitch = posePitch->toFloat();
        if (poseRoll)
            info.poseRoll = poseRoll->toFloat();

        return true;
    }

    bool ExifParser::hasExif()
    {
        return metadata->hasExif();
    }

    bool ExifParser::hasXmp()
    {
        return metadata->hasXmp();
    }

    bool ExifParser::hasTags()
    {
        return this->hasExif() || this->hasXmp();
    }

    namespace
    {
        std::unique_ptr<ExifParser> parserOf(const fs::path &path, exif::ReadResult result)
        {
            if (!result.metadata)
            {
                LOGD << "Cannot read EXIF data: " << io::toUtf8(path) << (result.message.empty() ? "" : " (" + result.message + ")");
                return nullptr;
            }
            return std::make_unique<ExifParser>(std::make_shared<const exif::ImageMetadata>(std::move(*result.metadata)));
        }
    } // namespace

    std::unique_ptr<ExifParser> readExifParser(const fs::path &path)
    {
        return parserOf(path, exif::metadataReader().read(path));
    }

    std::unique_ptr<ExifParser> readExifParser(const fs::path &path, exif::PendingRead &pending)
    {
        return parserOf(path, pending.get());
    }

}
