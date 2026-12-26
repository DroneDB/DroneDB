/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef DJMD_BUILDER_H
#define DJMD_BUILDER_H

#include <bit>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "mathutil.h"

// Makes the bytes of samples of the DJI metadata track (protocol buffers) in code
namespace testutils::djmd
{
    using ddb::kDegToRad;

    // A protocol buffers message, field by field
    struct Message
    {
        std::string bytes;

        static void putVarint(std::string &out, std::uint64_t value)
        {
            while (value >= 0x80)
            {
                out.push_back(static_cast<char>(value | 0x80));
                value >>= 7;
            }
            out.push_back(static_cast<char>(value));
        }

        Message &key(std::uint32_t field, int wireType)
        {
            putVarint(bytes, field << 3 | wireType);
            return *this;
        }

        Message &number(std::uint32_t field, std::int64_t value)
        {
            key(field, 0);
            putVarint(bytes, static_cast<std::uint64_t>(value));
            return *this;
        }

        Message &fixed(std::uint32_t field, int wireType, std::uint64_t bits, int size)
        {
            key(field, wireType);
            for (int i = 0; i < size; i++)
                bytes.push_back(static_cast<char>(bits >> (8 * i)));
            return *this;
        }

        Message &real(std::uint32_t field, double value)
        {
            return fixed(field, 1, std::bit_cast<std::uint64_t>(value), 8);
        }

        Message &single(std::uint32_t field, float value)
        {
            return fixed(field, 5, std::bit_cast<std::uint32_t>(value), 4);
        }

        Message &text(std::uint32_t field, const std::string &value)
        {
            key(field, 2);
            putVarint(bytes, value.size());
            bytes += value;
            return *this;
        }

        Message &message(std::uint32_t field, const Message &value)
        {
            return text(field, value.bytes);
        }
    };

    // A device of a frame; subType 0 declares no type
    inline Message device(int subType)
    {
        Message header;
        header.number(1, 1);
        if (subType)
            header.number(3, subType);
        return Message().message(1, header);
    }

    struct Gps
    {
        double lat = 55.413910 * kDegToRad;
        double lon = 25.385668 * kDegToRad;
        int unit = 0; // not written
        int status = 0;
        std::optional<std::int64_t> altitude = 294126;

        Message build() const
        {
            Message position;
            if (unit)
                position.number(1, unit);
            position.real(2, lat).real(3, lon);
            Message gps;
            gps.message(1, position);
            if (altitude)
                gps.number(2, *altitude);
            if (status)
                gps.number(3, status);
            return gps;
        }
    };

    inline Message attitude(int pitch, int roll, int yaw)
    {
        Message euler;
        if (pitch)
            euler.number(1, pitch);
        if (roll)
            euler.number(2, roll);
        if (yaw)
            euler.number(3, yaw);
        return euler;
    }

    inline Message drone(const Gps &gps)
    {
        return device(2)
            .message(3, attitude(-27, 51, -904))
            .message(4, gps.build())
            .message(5, Message().single(1, 100410.656f));
    }

    inline Message gimbal(int subType = 3) { return device(subType).message(3, attitude(-293, 0, -900)); }

    inline std::string sample(const std::vector<Message> &devices)
    {
        Message frame;
        frame.message(1, Message().number(2, 1234)); // the header of the frame
        frame.message(2, device(1));
        std::uint32_t field = 3;
        for (const Message &item : devices)
            frame.message(field++, item);
        return Message().message(3, frame).bytes;
    }

    // The first sample of a djmd track: the description of the clip, then a frame
    inline std::string clipSample(const std::string &protocol, const std::string &model,
                                  const std::string &frame = {})
    {
        Message header;
        header.text(1, protocol);
        if (!model.empty())
            header.text(10, model);
        return Message().message(1, Message().message(1, header)).bytes + frame;
    }
} // namespace testutils::djmd

#endif // DJMD_BUILDER_H
