/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

#include "dji_telemetry.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <fstream>

#include "exceptions.h"
#include "gdal_open_policy.h"
#include "mathutil.h"
#include "mio.h"
#include "protobuf_wire.h"
#include "stringutil.h"

namespace ddb
{
    namespace
    {
        using protowire::Field;
        using protowire::Reader;
        using protowire::WireType;

        // ------------------------------------------------------------- djmd sample

        // Field numbers of the messages of a djmd sample. A sample holds the description of the
        // clip (first sample only) and one frame, with one message per device. Each device states
        // its type in its header.
        namespace tag
        {
            constexpr std::uint32_t kClipMeta = 1;
            constexpr std::uint32_t kClipMetaHeader = 1;
            constexpr std::uint32_t kProtoFileName = 1;
            constexpr std::uint32_t kModel = 10;
            constexpr std::uint32_t kFrame = 3;
            constexpr std::uint32_t kFrameHeader = 1;
            constexpr std::uint32_t kDeviceHeader = 1;
            constexpr std::uint32_t kDeviceSubType = 3;
            constexpr std::uint32_t kAttitude = 3; // of a drone or a gimbal
            constexpr std::uint32_t kGpsBasic = 4; // of a drone
            constexpr std::uint32_t kRelativeAltitude = 5;
            constexpr std::uint32_t kPosition = 1; // of GpsBasic
            constexpr std::uint32_t kAltitude = 2;
            constexpr std::uint32_t kStatus = 3;
            constexpr std::uint32_t kUnit = 1; // of the position
            constexpr std::uint32_t kLatitude = 2;
            constexpr std::uint32_t kLongitude = 3;
            constexpr std::uint32_t kPitch = 1; // of an attitude, in tenths of degree
            constexpr std::uint32_t kRoll = 2;
            constexpr std::uint32_t kYaw = 3;
        } // namespace tag

        constexpr std::uint64_t kSubTypeDrone = 2;
        constexpr std::uint64_t kSubTypeGimbal = 3;
        constexpr std::uint64_t kStatusInvalid = 1;
        constexpr std::uint64_t kUnitDegrees = 1;

        // These products write degrees and state no unit, which means radians in the schema
        constexpr std::array<std::string_view, 4> kDegreeProducts = {"NEO2", "Mavic4", "Mini5Pro",
                                                                     "Lito_X1"};

        // The gimbal yaw of these products is a heading from north. On other products it can be
        // off by tens of degrees, so it is left out; a product goes here after a check on a real
        // file.
        constexpr std::array<std::string_view, 4> kTrueGimbalYawProducts = {"wm265t", "wm265e",
                                                                            "wa345t", "wa345e"};

        template <std::size_t N>
        bool contains(const std::array<std::string_view, N> &list, std::string_view item)
        {
            return std::find(list.begin(), list.end(), item) != list.end();
        }

        // "dvtm_wm265t.proto" -> "wm265t"
        std::string_view productName(std::string_view protocol)
        {
            constexpr std::string_view prefix = "dvtm_";
            constexpr std::string_view suffix = ".proto";
            if (protocol.starts_with(prefix))
                protocol.remove_prefix(prefix.size());
            if (protocol.ends_with(suffix))
                protocol.remove_suffix(suffix.size());
            return protocol;
        }

        // The first field with this number and type. The whole message is read, so that a
        // truncated one is not taken as good.
        std::optional<Field> findField(Reader message, std::uint32_t number, WireType type)
        {
            std::optional<Field> found;
            Field field;
            while (message.next(field))
                if (!found && field.number == number && field.type == type)
                    found = field;
            return found;
        }

        std::optional<Reader> findMessage(const Reader &message, std::uint32_t number)
        {
            const auto field = findField(message, number, WireType::Length);
            if (!field)
                return std::nullopt;
            return message.nested(*field);
        }

        // proto3 does not write a zero: an absent number of a message that is there is 0
        std::uint64_t varintOf(const Reader &message, std::uint32_t number)
        {
            const auto field = findField(message, number, WireType::Varint);
            return field ? field->value : 0;
        }

        std::string stringOf(const Reader &message, std::uint32_t number)
        {
            const auto field = findField(message, number, WireType::Length);
            return field ? std::string(field->bytes) : std::string();
        }

        struct GpsFix
        {
            double lat = 0.0;
            double lon = 0.0;
            std::optional<double> altitude; // m
        };

        // The position of a GpsBasic message, or nothing when it has none that is valid
        std::optional<GpsFix> readGpsBasic(const Reader &gps, std::string_view product)
        {
            const auto position = findMessage(gps, tag::kPosition);
            if (!position || varintOf(gps, tag::kStatus) == kStatusInvalid)
                return std::nullopt;

            const auto lat = findField(*position, tag::kLatitude, WireType::Fixed64);
            const auto lon = findField(*position, tag::kLongitude, WireType::Fixed64);
            GpsFix fix;
            fix.lat = lat ? lat->asDouble() : 0.0;
            fix.lon = lon ? lon->asDouble() : 0.0;

            // Some products state no unit and write degrees. Values that cannot be radians are
            // degrees; both are tested together, or (1.3, 103.8) would be read in two units.
            const bool degrees = varintOf(*position, tag::kUnit) == kUnitDegrees ||
                                 std::abs(fix.lat) > kPi / 2 || std::abs(fix.lon) > kPi ||
                                 contains(kDegreeProducts, product);
            if (!degrees)
            {
                fix.lat = rad2deg(fix.lat);
                fix.lon = rad2deg(fix.lon);
            }
            if (!isValidFix(fix.lat, fix.lon))
                return std::nullopt;

            if (const auto altitude = findField(gps, tag::kAltitude, WireType::Varint))
                fix.altitude = static_cast<double>(altitude->asInt()) / 1000.0; // mm
            return fix;
        }

        // The GpsBasic of a device that does not declare to be a drone (the GPS remote of an
        // action camera): a field that holds a position with a latitude and a longitude
        std::optional<Reader> findUndeclaredGps(Reader device)
        {
            Field field;
            while (device.next(field))
            {
                if (field.number == tag::kDeviceHeader || field.type != WireType::Length)
                    continue;
                try
                {
                    const Reader candidate = device.nested(field);
                    const auto position = findMessage(candidate, tag::kPosition);
                    if (position && findField(*position, tag::kLatitude, WireType::Fixed64) &&
                        findField(*position, tag::kLongitude, WireType::Fixed64))
                        return candidate;
                }
                catch (const protowire::WireException &)
                {
                    // Not a message, a string for example: it is not the field looked for
                }
            }
            return std::nullopt;
        }

        Attitude readAttitude(const Reader &euler)
        {
            const auto degrees = [&euler](std::uint32_t number)
            {
                return static_cast<double>(static_cast<std::int64_t>(varintOf(euler, number))) / 10.0;
            };
            Attitude attitude;
            attitude.pitch = degrees(tag::kPitch);
            attitude.roll = degrees(tag::kRoll);
            attitude.yaw = degrees(tag::kYaw);
            return attitude;
        }

        DecodedTelemetry decodeFrame(const Reader &frame, std::string_view product, double t)
        {
            DecodedTelemetry result;
            result.sample.t = t;

            std::optional<Reader> drone;
            std::optional<Reader> gimbal;
            std::vector<Reader> undeclared;

            Reader devices = frame;
            Field field;
            while (devices.next(field))
            {
                if (field.number == tag::kFrameHeader || field.type != WireType::Length)
                    continue;

                const Reader device = devices.nested(field);
                const auto header = findMessage(device, tag::kDeviceHeader);
                const std::uint64_t subType = header ? varintOf(*header, tag::kDeviceSubType) : 0;

                // A device with no declared type is never taken as the gimbal
                if (subType == kSubTypeDrone)
                {
                    if (!drone && findMessage(device, tag::kGpsBasic))
                        drone = device;
                }
                else if (subType == kSubTypeGimbal)
                {
                    if (!gimbal)
                        gimbal = device;
                }
                else
                    undeclared.push_back(device);
            }

            std::optional<GpsFix> fix;
            if (drone)
                fix = readGpsBasic(*findMessage(*drone, tag::kGpsBasic), product);
            else
                for (const Reader &device : undeclared)
                    if (const auto gps = findUndeclaredGps(device))
                    {
                        fix = readGpsBasic(*gps, product);
                        if (fix)
                            break;
                    }
            if (!fix)
                return result;

            TelemetrySample &sample = result.sample;
            sample.lat = fix->lat;
            sample.lon = fix->lon;
            sample.absAlt = fix->altitude;

            if (drone)
            {
                if (const auto euler = findMessage(*drone, tag::kAttitude))
                    sample.drone = readAttitude(*euler);
                if (const auto relative = findMessage(*drone, tag::kRelativeAltitude))
                {
                    const auto value = findField(*relative, 1, WireType::Fixed32);
                    const double millimetres = value ? value->asFloat() : 0.0;
                    if (std::isfinite(millimetres))
                        sample.relAlt = millimetres / 1000.0;
                }
            }
            if (gimbal)
                if (const auto euler = findMessage(*gimbal, tag::kAttitude))
                {
                    sample.gimbal = readAttitude(*euler);
                    if (!contains(kTrueGimbalYawProducts, product))
                        sample.gimbal.yaw.reset();
                }

            if (sample.absAlt)
                sample.altitudeKind = AltitudeKind::Absolute;
            else if (sample.relAlt)
                sample.altitudeKind = AltitudeKind::AboveTakeoff;

            result.status = TelemetryStatus::Fix;
            return result;
        }

        DecodedTelemetry damaged(double t)
        {
            DecodedTelemetry result;
            result.status = TelemetryStatus::Damaged;
            result.sample.t = t;
            return result;
        }

        // ------------------------------------------------------------- captions

        void skipSpaces(std::string_view &s)
        {
            while (!s.empty() && str::isSpaceChar(s.front()))
                s.remove_prefix(1);
        }

        bool skipChar(std::string_view &s, char c)
        {
            skipSpaces(s);
            if (s.empty() || s.front() != c)
                return false;
            s.remove_prefix(1);
            return true;
        }

        // Takes the decimal number at the start of s ("-12.5"), after any spaces
        std::optional<double> takeNumber(std::string_view &s)
        {
            skipSpaces(s);
            // from_chars also reads "inf" and "nan", which no caption means
            const std::size_t digit = !s.empty() && s.front() == '-' ? 1 : 0;
            if (digit >= s.size() || !str::isDigitChar(s[digit]))
                return std::nullopt;

            double value = 0.0;
            const auto [end, error] = std::from_chars(s.data(), s.data() + s.size(), value);
            if (error != std::errc())
                return std::nullopt;
            s.remove_prefix(static_cast<std::size_t>(end - s.data()));
            return value;
        }

        // What follows "key :" the first time it is in the text
        std::optional<std::string_view> valueOf(std::string_view text, std::string_view key)
        {
            for (std::size_t at = text.find(key); at != std::string_view::npos;
                 at = text.find(key, at + 1))
            {
                std::string_view rest = text.substr(at + key.size());
                if (skipChar(rest, ':'))
                {
                    skipSpaces(rest);
                    return rest;
                }
            }
            return std::nullopt;
        }

        std::optional<double> numberOf(std::string_view text, std::string_view key)
        {
            auto value = valueOf(text, key);
            return value ? takeNumber(*value) : std::nullopt;
        }

        // A number written with a decimal point. Old firmware writes the focal length and the zoom
        // under the same names as whole numbers in another scale ("focal_len : 240" is 24 mm), so
        // a whole number is not used.
        std::optional<double> decimalOf(std::string_view text, std::string_view key)
        {
            auto value = valueOf(text, key);
            if (!value)
                return std::nullopt;

            const std::string_view before = *value;
            const auto number = takeNumber(*value);
            const std::string_view written = before.substr(0, before.size() - value->size());
            if (!number || *number <= 0 || written.find('.') == std::string_view::npos)
                return std::nullopt;
            return number;
        }

        struct TupleItem
        {
            double value = 0.0;
            std::string_view number; // as written
            std::string_view suffix; // a unit, "M" or "°"
        };

        // The three numbers of "(a, b, c)". `closed` is false when the parenthesis never ends,
        // which is a cut caption.
        std::optional<std::array<TupleItem, 3>> readTuple(std::string_view text, bool &closed)
        {
            const std::size_t end = text.find(')');
            closed = end != std::string_view::npos;
            if (!closed || !skipChar(text, '('))
                return std::nullopt;

            std::string_view inside = text.substr(0, text.find(')'));
            std::array<TupleItem, 3> items;
            for (std::size_t i = 0; i < items.size(); i++)
            {
                skipSpaces(inside);
                const std::string_view before = inside;
                const auto value = takeNumber(inside);
                if (!value)
                    return std::nullopt;

                const std::size_t comma = inside.find(',');
                const bool last = i + 1 == items.size();
                if (last != (comma == std::string_view::npos))
                    return std::nullopt;

                items[i].value = *value;
                items[i].number = before.substr(0, before.size() - inside.size());
                items[i].suffix = inside.substr(0, comma);
                while (!items[i].suffix.empty() && str::isSpaceChar(items[i].suffix.back()))
                    items[i].suffix.remove_suffix(1);
                if (!last)
                    inside.remove_prefix(comma + 1);
            }
            return items;
        }

        // The height above the take-off point of the tuple families: "H 45.60m" or "BAROMETER:0.3"
        std::optional<double> tupleHeight(std::string_view text)
        {
            for (std::size_t at = text.find('H'); at != std::string_view::npos;
                 at = text.find('H', at + 1))
            {
                // "H" alone: not the "H.S" speed nor the end of a word
                if (at > 0 && (str::isAlnumChar(text[at - 1]) || text[at - 1] == '.'))
                    continue;
                std::string_view rest = text.substr(at + 1);
                if (rest.empty() || !str::isSpaceChar(rest.front()))
                    continue;
                const auto height = takeNumber(rest);
                if (height && skipChar(rest, 'm'))
                    return height;
            }
            return numberOf(text, "BAROMETER");
        }

        // "F.PRY (pitch, roll, yaw)" of the aircraft, "G.PRY" of the gimbal
        Attitude pryOf(std::string_view text, std::string_view key)
        {
            Attitude attitude;
            const std::size_t at = text.find(key);
            if (at == std::string_view::npos)
                return attitude;

            bool closed = false;
            if (const auto items = readTuple(text.substr(at + key.size()), closed))
            {
                attitude.pitch = (*items)[0].value;
                attitude.roll = (*items)[1].value;
                attitude.yaw = (*items)[2].value;
            }
            return attitude;
        }

        // [latitude: ..] [longitude: ..], with the altitudes and the gimbal angles when written
        TelemetryStatus parseBracketCaption(std::string_view text, std::string_view latitude,
                                            TelemetrySample &sample)
        {
            auto longitude = valueOf(text, "[longitude");
            if (!longitude)
                longitude = valueOf(text, "[longtitude"); // the spelling of the Mavic 2

            const auto lat = takeNumber(latitude);
            const auto lon = longitude ? takeNumber(*longitude) : std::nullopt;
            if (!lat || !lon)
                return TelemetryStatus::Damaged;
            sample.lat = *lat;
            sample.lon = *lon;

            sample.relAlt = numberOf(text, "rel_alt");
            sample.absAlt = numberOf(text, "abs_alt");
            if (sample.absAlt)
                sample.altitudeKind = AltitudeKind::Absolute;
            else if (sample.relAlt)
                sample.altitudeKind = AltitudeKind::AboveTakeoff;
            else if ((sample.absAlt = numberOf(text, "[altitude")))
                sample.altitudeKind = AltitudeKind::Unknown;

            sample.gimbal.yaw = numberOf(text, "gb_yaw");
            sample.gimbal.pitch = numberOf(text, "gb_pitch");
            sample.gimbal.roll = numberOf(text, "gb_roll");
            sample.focal35 = decimalOf(text, "focal_len");
            sample.zoom = decimalOf(text, "dzoom_ratio");
            return TelemetryStatus::Fix;
        }

        // GPS (lon, lat, satellites) or RTK (..), and GPS(lat,lon,0.0M). The order of the first
        // two values depends on the family, which only the third value tells: both orders can be
        // valid positions, so any other third value gives no position.
        TelemetryStatus parseTupleCaption(std::string_view text, TelemetrySample &sample)
        {
            for (std::size_t at = 0; at < text.size(); at++)
            {
                std::string_view rest = text.substr(at);
                if (!(rest.starts_with("GPS") || rest.starts_with("RTK")) ||
                    (at > 0 && str::isAlnumChar(text[at - 1])))
                    continue;
                rest.remove_prefix(3);
                skipSpaces(rest);
                if (rest.empty() || rest.front() != '(')
                    continue;

                bool closed = false;
                const auto items = readTuple(rest, closed);
                if (!closed)
                    return TelemetryStatus::Damaged;
                if (!items || !(*items)[0].suffix.empty() || !(*items)[1].suffix.empty())
                    return TelemetryStatus::NoPosition;

                const auto &[first, second, third] = *items;
                const bool satellites =
                    third.suffix.empty() &&
                    std::all_of(third.number.begin(), third.number.end(), str::isDigitChar);
                if (third.suffix == "M") // the "M" value only names the family, it is no altitude
                {
                    sample.lat = first.value;
                    sample.lon = second.value;
                }
                else if (satellites)
                {
                    sample.lon = first.value;
                    sample.lat = second.value;
                }
                else
                    return TelemetryStatus::NoPosition;

                sample.relAlt = tupleHeight(text);
                if (sample.relAlt)
                    sample.altitudeKind = AltitudeKind::AboveTakeoff;
                sample.drone = pryOf(text, "F.PRY");
                sample.gimbal = pryOf(text, "G.PRY");
                return TelemetryStatus::Fix;
            }
            return TelemetryStatus::NoPosition;
        }

        // ------------------------------------------------------------- SRT

        // Reads one line, without its end. No more than kMaxCaptionBytes + 1 bytes of it are
        // kept, so that a file without line ends is not loaded whole.
        bool readLine(std::streambuf &in, std::string &line)
        {
            using Traits = std::streambuf::traits_type;
            line.clear();
            auto c = in.sbumpc();
            if (Traits::eq_int_type(c, Traits::eof()))
                return false;

            for (; !Traits::eq_int_type(c, Traits::eof()); c = in.sbumpc())
            {
                const char byte = Traits::to_char_type(c);
                if (byte == '\n')
                    break;
                if (line.size() <= kMaxCaptionBytes)
                    line.push_back(byte);
            }
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            return true;
        }

        // The start, in seconds, of "HH:MM:SS,mmm --> HH:MM:SS,mmm"
        std::optional<double> cueStart(std::string_view line)
        {
            const auto take = [&line](std::uint32_t &value)
            {
                skipSpaces(line);
                const auto [end, error] =
                    std::from_chars(line.data(), line.data() + line.size(), value);
                if (error != std::errc())
                    return false;
                line.remove_prefix(static_cast<std::size_t>(end - line.data()));
                return true;
            };

            std::uint32_t hours = 0, minutes = 0, seconds = 0, fraction = 0;
            if (!take(hours) || !skipChar(line, ':') || !take(minutes) || !skipChar(line, ':') ||
                !take(seconds) || line.empty() || (line.front() != ',' && line.front() != '.'))
                return std::nullopt;
            line.remove_prefix(1);

            const std::size_t size = line.size();
            if (!take(fraction))
                return std::nullopt;
            const double scale = std::pow(10.0, static_cast<double>(size - line.size()));

            return hours * 3600.0 + minutes * 60.0 + seconds + fraction / scale;
        }

    } // namespace

    const char *altitudeKindName(AltitudeKind kind)
    {
        switch (kind)
        {
        case AltitudeKind::Absolute:
            return "absolute";
        case AltitudeKind::AboveTakeoff:
            return "aboveTakeoff";
        case AltitudeKind::Unknown:
            break;
        }
        return "unknown";
    }

    bool isValidFix(double lat, double lon)
    {
        // Both comparisons are false for a NaN
        return std::abs(lat) <= 90.0 && std::abs(lon) <= 180.0 && !(lat == 0.0 && lon == 0.0);
    }

    DjmdClipMeta readDjmdClipMeta(std::string_view sample)
    {
        DjmdClipMeta meta;
        if (sample.size() > kMaxTelemetrySampleBytes)
            return meta;
        try
        {
            if (const auto clip = findMessage(Reader(sample), tag::kClipMeta))
                if (const auto header = findMessage(*clip, tag::kClipMetaHeader))
                {
                    meta.protocol = stringOf(*header, tag::kProtoFileName);
                    meta.model = stringOf(*header, tag::kModel);
                }
        }
        catch (const protowire::WireException &)
        {
            // A damaged sample states nothing
        }
        return meta;
    }

    DecodedTelemetry decodeDjmdSample(std::string_view sample, std::string_view protocol, double t)
    {
        if (sample.empty() || sample.size() > kMaxTelemetrySampleBytes)
            return damaged(t);
        try
        {
            if (const auto frame = findMessage(Reader(sample), tag::kFrame))
                return decodeFrame(*frame, productName(protocol), t);
        }
        catch (const protowire::WireException &)
        {
            return damaged(t);
        }

        DecodedTelemetry result;
        result.sample.t = t;
        return result;
    }

    DecodedTelemetry parseDjiCaption(std::string_view text, double t)
    {
        // A text track sample can be filled with NUL bytes after the text
        text = text.substr(0, text.find('\0'));
        if (text.size() > kMaxCaptionBytes)
            return damaged(t);

        DecodedTelemetry result;
        result.sample.t = t;

        const auto latitude = valueOf(text, "[latitude");
        result.status = latitude ? parseBracketCaption(text, *latitude, result.sample)
                                 : parseTupleCaption(text, result.sample);
        if (result.status == TelemetryStatus::Fix &&
            !isValidFix(result.sample.lat, result.sample.lon))
            result.status = TelemetryStatus::NoPosition;

        if (result.status != TelemetryStatus::Fix)
        {
            result.sample = TelemetrySample{};
            result.sample.t = t;
        }
        return result;
    }

    DecodedTelemetry decodeTextTrackSample(std::string_view sample, double t)
    {
        if (sample.size() < 2)
            return damaged(t);

        const std::size_t length = static_cast<std::size_t>(static_cast<std::uint8_t>(sample[0])) << 8 |
                                   static_cast<std::uint8_t>(sample[1]);
        if (length > sample.size() - 2)
            return damaged(t);
        return parseDjiCaption(sample.substr(2, length), t);
    }

    void readSrtSidecar(const fs::path &path,
                        const std::function<bool(const DecodedTelemetry &)> &visit)
    {
        gdalopen::requireUserFileOpens("video");

        std::error_code error;
        const std::uintmax_t size = fs::file_size(path, error);
        if (error)
            throw FSException("Cannot read " + io::toUtf8(path) + ": " + error.message(), error);
        if (size > kMaxSrtBytes)
            throw InvalidArgsException("The subtitle file is larger than " +
                                       std::to_string(kMaxSrtBytes / (1024 * 1024)) + " MiB");

        std::ifstream in(path, std::ios::binary);
        if (!in)
            throw FSException("Cannot open " + io::toUtf8(path));

        std::string line;
        std::string text;
        std::optional<double> start; // of the cue being read
        bool tooLong = false;
        bool firstLine = true;

        const auto endCue = [&]()
        {
            if (!start)
                return true;
            const DecodedTelemetry cue = tooLong ? damaged(*start) : parseDjiCaption(text, *start);
            start.reset();
            return visit(cue);
        };

        while (readLine(*in.rdbuf(), line))
        {
            if (firstLine && line.starts_with("\xEF\xBB\xBF")) // byte order mark
                line.erase(0, 3);
            firstLine = false;

            if (line.find("-->") != std::string::npos)
            {
                if (!endCue())
                    return;
                start = cueStart(line);
                text.clear();
                tooLong = false;
                if (!start && !visit(damaged(0.0)))
                    return;
            }
            else if (line.empty())
            {
                if (!endCue())
                    return;
            }
            else if (start)
            {
                if (text.size() + line.size() >= kMaxCaptionBytes)
                    tooLong = true;
                else
                    text.append(line).push_back('\n');
            }
        }
        endCue();
    }

    GlitchGate::GlitchGate(Keep keep) : keep_(std::move(keep)) {}

    void GlitchGate::push(const TelemetrySample &fix)
    {
        if (!recent_.empty())
        {
            judge(fix);
            return;
        }

        waiting_.push_back(fix);
        // The times do not go back, so only the fix that just came can be a window later than
        // the oldest one that waits
        while (waiting_.back().t - waiting_.front().t >= kGateWindowSeconds)
        {
            const TelemetrySample &first = waiting_.front();
            const TelemetrySample &later = waiting_.back();
            if (haversineMeters(first.lon, first.lat, later.lon, later.lat) <=
                kGateMaxSpeed * (later.t - first.t))
            {
                acceptFirst();
                return;
            }
            waiting_.pop_front();
            ++dropped_;
        }
    }

    void GlitchGate::finish()
    {
        if (!waiting_.empty())
            acceptFirst();
    }

    void GlitchGate::acceptFirst()
    {
        accept(waiting_.front());
        for (std::size_t i = 1; i < waiting_.size(); i++)
            judge(waiting_[i]);
        waiting_.clear();
    }

    void GlitchGate::accept(const TelemetrySample &fix)
    {
        recent_.push_back({fix.t, fix.lat, fix.lon});
        keep_(fix);
    }

    void GlitchGate::judge(const TelemetrySample &fix)
    {
        // The reference is the last kept fix that is a window older, else the first kept one
        while (recent_.size() > 1 && fix.t - recent_[1].t >= kGateWindowSeconds)
            recent_.pop_front();

        const Point &reference = recent_.front();
        const double seconds = std::max(fix.t - reference.t, kGateWindowSeconds);
        if (haversineMeters(reference.lon, reference.lat, fix.lon, fix.lat) >
            kGateMaxSpeed * seconds)
            ++dropped_;
        else
            accept(fix);
    }

    GatedTrack gateGlitches(const std::vector<TelemetrySample> &fixes)
    {
        GatedTrack track;
        GlitchGate gate([&track](const TelemetrySample &fix) { track.samples.push_back(fix); });
        for (const TelemetrySample &fix : fixes)
            gate.push(fix);
        gate.finish();
        track.dropped = gate.dropped();
        return track;
    }

    Decimator::Decimator(double maxRateHz, Keep keep) : keep_(std::move(keep))
    {
        // The times of frames and cues are rounded: a sample this much early is on time
        constexpr double kTolerance = 0.005;
        step_ = 1.0 / maxRateHz - kTolerance;
    }

    void Decimator::push(const TelemetrySample &sample)
    {
        last_ = sample;
        if (keptAt_ && sample.t - *keptAt_ < step_)
            return;
        keptAt_ = sample.t;
        keep_(sample);
    }

    void Decimator::finish()
    {
        if (last_ && keptAt_ && last_->t > *keptAt_)
        {
            keptAt_ = last_->t;
            keep_(*last_);
        }
    }

    std::vector<TelemetrySample> decimateTrack(const std::vector<TelemetrySample> &samples,
                                               double maxRateHz)
    {
        std::vector<TelemetrySample> kept;
        Decimator decimator(maxRateHz, [&kept](const TelemetrySample &sample) { kept.push_back(sample); });
        for (const TelemetrySample &sample : samples)
            decimator.push(sample);
        decimator.finish();
        return kept;
    }
} // namespace ddb
