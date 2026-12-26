/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef PROTOBUF_WIRE_H
#define PROTOBUF_WIRE_H

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "exceptions.h"

// A reader of the protocol buffers wire format, with no schema: field numbers, wire types and
// values. It reads the telemetry that drones store in videos, whose schema files are not
// published for most products. The bytes come from a user file, so every length is checked
// against the bytes that are left, and nothing is allocated.
namespace ddb::protowire
{
    // How deep messages may nest: a hostile file must not make the reader go on for ever
    inline constexpr int kMaxDepth = 16;

    // The bytes are not a protocol buffers message
    class WireException : public AppException
    {
        using AppException::AppException;
    };

    // The wire types that exist in proto3 (the deprecated groups are refused)
    enum class WireType : std::uint8_t
    {
        Varint = 0,
        Fixed64 = 1,
        Length = 2,
        Fixed32 = 5
    };

    struct Field
    {
        std::uint32_t number = 0;
        WireType type = WireType::Varint;
        // The value of a varint, fixed32 or fixed64 field (its bits)
        std::uint64_t value = 0;
        // The payload of a length-delimited field: a string, bytes or a nested message. It points
        // into the bytes the reader was made with.
        std::string_view bytes;

        // The value of an int32 or int64 varint: a negative number is written in two's complement
        std::int64_t asInt() const { return static_cast<std::int64_t>(value); }
        // The value of a fixed64 field as a double, of a fixed32 field as a float
        double asDouble() const;
        float asFloat() const;
    };

    // Reads the fields of one message, in the order they are written. A copy of a reader reads on
    // from the same place, on its own.
    class Reader
    {
      public:
        explicit Reader(std::string_view message) : Reader(message, 0) {}

        // Reads the next field into `field`. False at the end of the message.
        // @throws WireException when the message is truncated or not well formed
        bool next(Field &field);

        // A reader of the message that is the payload of `field`, one level deeper
        // @throws WireException when the field is not length-delimited or the depth is over kMaxDepth
        Reader nested(const Field &field) const;

        // How many messages this one is nested in
        int depth() const { return depth_; }

      private:
        Reader(std::string_view message, int depth) : left_(message), depth_(depth) {}

        std::uint64_t varint();
        std::string_view take(std::uint64_t size);
        std::uint64_t fixed(std::size_t size);

        std::string_view left_;
        int depth_;
    };
} // namespace ddb::protowire

#endif // PROTOBUF_WIRE_H
