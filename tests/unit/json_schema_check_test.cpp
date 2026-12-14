/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// The JSON Schema subset checker of the contract tests (json_schema_check.h): each keyword
// accepts what it should and reports what it should not, so a contract schema is enforced.

#include <fstream>
#include <stdexcept>
#include <string>

#include "gtest/gtest.h"
#include "json.h"
#include "json_schema_check.h"
#include "test.h"
#include "testarea.h"

namespace
{
    using testutils::JsonSchemaCheck;

    class SchemaCheck : public ::testing::Test
    {
    protected:
        std::unique_ptr<TestArea> ta;
        std::unique_ptr<JsonSchemaCheck> check;

        void SetUp() override
        {
            ta = std::make_unique<TestArea>(TEST_NAME, true);
            check = std::make_unique<JsonSchemaCheck>(ta->getFolder("schemas"));
        }

        void schema(const std::string &file, const json &content)
        {
            std::ofstream(ta->getFolder("schemas") / file) << content.dump();
        }

        bool valid(const json &instance, const std::string &file = "s.schema.json")
        {
            return check->validate(instance, file).empty();
        }
    };

    TEST_F(SchemaCheck, EachKeywordAcceptsAndRefuses)
    {
        struct Row
        {
            const char *schema, *accepted, *refused;
        };
        const Row rows[] = {
            {R"({"type": ["integer", "null"]})", "null", "5.0"}, // an integer is a JSON integer literal
            {R"({"type": "number"})", "5", "true"},
            {R"({"required": ["a"]})", R"({"a": 1})", "{}"},
            {R"({"properties": {"a": {"type": "string"}}})", R"({"a": "x"})", R"({"a": 1})"},
            {R"({"properties": {"a": {}}, "additionalProperties": false})", R"({"a": 1})", R"({"a": 1, "c": 1})"},
            {R"({"additionalProperties": {"type": "integer"}})", R"({"1": 2})", R"({"1": "2"})"},
            {R"({"items": {"type": "number"}})", "[1, 2.5]", R"([1, "2"])"},
            {R"({"minItems": 2})", "[1, 2]", "[1]"},
            {R"({"maxItems": 2})", "[1, 2]", "[1, 2, 3]"},
            {R"({"enum": ["a", 1]})", "1", R"("b")"},
            {R"({"const": "Feature"})", R"("Feature")", R"("Collection")"},
            {R"({"pattern": "^[0-9a-f]{4}$"})", R"("00af")", R"("00AF")"},
            {R"({"minLength": 2})", R"("ab")", R"("a")"},
            {R"({"minimum": 0})", "0", "-0.1"},
            {R"({"maximum": 1})", "1", "2"},
            // An integer is also a number: two branches match
            {R"({"oneOf": [{"type": "integer"}, {"type": "number"}]})", "1.5", "1"},
            {R"({"anyOf": [{"type": "string"}, {"type": "null"}]})", "null", "1"},
            {R"({"allOf": [{"type": "integer"}, {"minimum": 3}]})", "3", "2"},
        };
        int n = 0;
        for (const auto &row : rows)
        {
            SCOPED_TRACE(row.schema);
            const std::string file = std::to_string(n++) + ".schema.json"; // a schema is read once
            schema(file, json::parse(row.schema));
            EXPECT_TRUE(valid(json::parse(row.accepted), file)) << row.accepted;
            EXPECT_FALSE(valid(json::parse(row.refused), file)) << row.refused;
        }
    }

    TEST_F(SchemaCheck, References)
    {
        schema("defs.schema.json", json::parse(R"({"$defs": {"id": {"type": "string", "minLength": 1}}, "type": "boolean"})"));
        schema("s.schema.json", json::parse(R"({"type": "object", "properties": {
            "id": {"$ref": "defs.schema.json#/$defs/id"},
            "flag": {"$ref": "defs.schema.json"},
            "local": {"$ref": "#/$defs/n"}}, "$defs": {"n": {"type": "integer"}}})"));
        EXPECT_TRUE(valid({{"id", "x"}, {"flag", true}, {"local", 1}}));
        EXPECT_FALSE(valid({{"id", ""}}));
        EXPECT_FALSE(valid({{"flag", 1}}));
        EXPECT_FALSE(valid({{"local", "1"}}));
    }

    TEST_F(SchemaCheck, ErrorsNameTheLocation)
    {
        schema("s.schema.json", json::parse(R"({"type": "array", "items": {"type": "object",
            "properties": {"a/b": {"type": "integer"}}}})"));
        const auto errors = check->validate(json::parse(R"([{"a/b": 1}, {"a/b": 1.5}])"), "s.schema.json");
        ASSERT_EQ(errors.size(), 1u);
        EXPECT_EQ(errors[0].rfind("/1/a~1b: ", 0), 0u) << errors[0];
    }

    // A keyword outside the subset would be ignored: it is an error instead
    TEST_F(SchemaCheck, UnsupportedKeywordThrows)
    {
        schema("s.schema.json", json::parse(R"({"type": "object", "if": {"required": ["a"]}})"));
        EXPECT_THROW(check->validate(json::object(), "s.schema.json"), std::runtime_error);

        schema("cycle.schema.json", json::parse(R"({"$ref": "#"})"));
        EXPECT_THROW(check->validate(1, "cycle.schema.json"), std::runtime_error);
    }
}
