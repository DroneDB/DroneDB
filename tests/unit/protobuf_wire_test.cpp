/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

#include <cstdint>
#include <string>

#include "gtest/gtest.h"
#include "protobuf_wire.h"

namespace
{
    using namespace ddb::protowire;

    std::string bytes(std::initializer_list<int> values)
    {
        std::string result;
        for (const int value : values)
            result.push_back(static_cast<char>(value));
        return result;
    }

    TEST(protobufWire, readsEveryWireType)
    {
        // 1: 300, 2: -30 as int32 (10 bytes), 3: the largest uint64, 4: fixed64 1.5,
        // 5: fixed32 2.5f, 6: a message with 1: 7
        const std::string message = bytes(
            {0x08, 0xAC, 0x02,
             0x10, 0xE2, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x01,
             0x18, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x01,
             0x21, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xF8, 0x3F,
             0x2D, 0x00, 0x00, 0x20, 0x40,
             0x32, 0x02, 0x08, 0x07});
        Reader reader(message);
        Field field;

        ASSERT_TRUE(reader.next(field));
        EXPECT_EQ(field.number, 1u);
        EXPECT_EQ(field.value, 300u);
        ASSERT_TRUE(reader.next(field));
        EXPECT_EQ(field.asInt(), -30);
        ASSERT_TRUE(reader.next(field));
        EXPECT_EQ(field.value, UINT64_MAX);
        ASSERT_TRUE(reader.next(field));
        EXPECT_EQ(field.type, WireType::Fixed64);
        EXPECT_DOUBLE_EQ(field.asDouble(), 1.5);
        ASSERT_TRUE(reader.next(field));
        EXPECT_EQ(field.type, WireType::Fixed32);
        EXPECT_FLOAT_EQ(field.asFloat(), 2.5f);

        ASSERT_TRUE(reader.next(field));
        EXPECT_EQ(field.number, 6u);
        Reader nested = reader.nested(field);
        EXPECT_EQ(nested.depth(), 1);
        Field inner;
        ASSERT_TRUE(nested.next(inner));
        EXPECT_EQ(inner.value, 7u);
        EXPECT_FALSE(nested.next(inner));
        EXPECT_FALSE(reader.next(field));
    }

    TEST(protobufWire, refusesTruncatedAndMalformedMessages)
    {
        const std::pair<const char *, std::string> cases[] = {
            {"key cut", bytes({0x80})},
            {"varint cut", bytes({0x08, 0x80})},
            {"varint over 64 bits",
             bytes({0x08, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x02})},
            {"varint of 11 bytes",
             bytes({0x08, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x00})},
            {"fixed64 cut", bytes({0x09, 1, 2, 3, 4, 5, 6, 7})},
            {"fixed32 cut", bytes({0x0D, 1, 2, 3})},
            {"length over the end", bytes({0x0A, 0x03, 'a', 'b'})},
            {"huge length",
             bytes({0x0A, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x01})},
            {"field number 0", bytes({0x00, 0x01})},
            {"group", bytes({0x0B})}};

        for (const auto &[name, message] : cases)
        {
            SCOPED_TRACE(name);
            Reader reader(message);
            Field field;
            EXPECT_THROW(reader.next(field), WireException);
        }
    }

    TEST(protobufWire, stopsAtTheNestingLimit)
    {
        // Each level is field 1 with the previous one as its payload
        std::string message;
        for (int i = 0; i <= kMaxDepth; i++)
            message = bytes({0x0A, static_cast<int>(message.size())}) + message;

        Reader reader(message);
        Field field;
        for (int i = 0; i < kMaxDepth; i++)
        {
            ASSERT_TRUE(reader.next(field));
            reader = reader.nested(field);
        }
        ASSERT_TRUE(reader.next(field));
        EXPECT_THROW(reader.nested(field), WireException);

        const std::string number = bytes({0x08, 0x01});
        Reader flat(number);
        ASSERT_TRUE(flat.next(field));
        EXPECT_THROW(flat.nested(field), WireException);
    }
} // namespace
