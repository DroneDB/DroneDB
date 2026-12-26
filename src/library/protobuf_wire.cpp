/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

#include "protobuf_wire.h"

#include <bit>

namespace ddb::protowire
{
    double Field::asDouble() const { return std::bit_cast<double>(value); }

    float Field::asFloat() const { return std::bit_cast<float>(static_cast<std::uint32_t>(value)); }

    std::uint64_t Reader::varint()
    {
        std::uint64_t result = 0;
        // 10 bytes of 7 bits hold 64 bits: the last one has room for a single bit
        for (int shift = 0; shift < 70; shift += 7)
        {
            const auto byte = static_cast<std::uint8_t>(take(1).front());
            if (shift == 63 && byte > 1)
                break;
            result |= static_cast<std::uint64_t>(byte & 0x7F) << shift;
            if ((byte & 0x80) == 0)
                return result;
        }
        throw WireException("A varint does not fit in 64 bits");
    }

    std::string_view Reader::take(std::uint64_t size)
    {
        if (size > left_.size())
            throw WireException("A message is truncated");

        const std::string_view taken = left_.substr(0, static_cast<std::size_t>(size));
        left_.remove_prefix(static_cast<std::size_t>(size));
        return taken;
    }

    std::uint64_t Reader::fixed(std::size_t size)
    {
        const std::string_view bytes = take(size);
        std::uint64_t result = 0;
        for (std::size_t i = 0; i < size; i++) // little-endian
            result |= static_cast<std::uint64_t>(static_cast<std::uint8_t>(bytes[i])) << (8 * i);
        return result;
    }

    bool Reader::next(Field &field)
    {
        if (left_.empty())
            return false;

        const std::uint64_t key = varint();
        const std::uint64_t number = key >> 3;
        if (number == 0 || number > 0x1FFFFFFF)
            throw WireException("A field number is out of range");

        field = Field{};
        field.number = static_cast<std::uint32_t>(number);
        field.type = static_cast<WireType>(key & 7);

        switch (field.type)
        {
        case WireType::Varint:
            field.value = varint();
            break;
        case WireType::Fixed64:
            field.value = fixed(8);
            break;
        case WireType::Length:
            field.bytes = take(varint());
            break;
        case WireType::Fixed32:
            field.value = fixed(4);
            break;
        default:
            throw WireException("A wire type is not supported");
        }
        return true;
    }

    Reader Reader::nested(const Field &field) const
    {
        if (field.type != WireType::Length)
            throw WireException("A field is not a message");
        if (depth_ >= kMaxDepth)
            throw WireException("Messages are nested too deeply");
        return Reader(field.bytes, depth_ + 1);
    }
} // namespace ddb::protowire
