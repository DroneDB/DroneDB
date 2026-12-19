/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef EXIF_TAG_BUILDERS_H
#define EXIF_TAG_BUILDERS_H

// Builders of the EXIF and XMP tags (exif_metadata.h) that the tests of the metadata readers make
// by hand, so that they need no image and no helper program, and the reader that gives them.

#include <string>
#include <utility>
#include <vector>

#include "exif_metadata.h"

namespace ddb::testtags
{
    inline exif::Tag::Component component(int32_t numerator, int32_t denominator)
    {
        exif::Tag::Component c;
        c.integer = denominator != 0 ? numerator / denominator : 0;
        c.real = denominator != 0 ? static_cast<float>(numerator) / static_cast<float>(denominator) : 0.0F;
        c.rational = {numerator, denominator};
        c.ok = true;
        return c;
    }

    // A Rational tag: "46/1 30/1 0/1"
    inline exif::Tag rationalTag(const std::string &key, const std::vector<exif::Rational> &values)
    {
        std::string text;
        exif::Tag::Components components;
        for (const auto &v : values)
        {
            if (!text.empty())
                text += " ";
            text += std::to_string(v.first) + "/" + std::to_string(v.second);
            components.push_back(component(v.first, v.second));
        }
        return exif::Tag(key, "Rational", values.size(), text, false, components);
    }

    // The components after the first two are empty, as the helper reports a tag that has only two
    inline exif::Tag shortRationalTag(const std::string &key, const std::vector<exif::Rational> &values)
    {
        exif::Tag full = rationalTag(key, values);
        exif::Tag::Components components;
        for (const auto &v : values)
            components.push_back(component(v.first, v.second));
        components.resize(3);
        return exif::Tag(key, "Rational", values.size(), full.toString(), false, components);
    }

    inline exif::Tag asciiTag(const std::string &key, const std::string &text)
    {
        exif::Tag::Components components;
        components.push_back(component(0, 1));
        return exif::Tag(key, "Ascii", text.size() + 1, text, false, components);
    }

    // An Ascii tag of digits, whose number is the first component (SubSecTimeOriginal)
    inline exif::Tag asciiNumberTag(const std::string &key, const std::string &digits)
    {
        exif::Tag::Components components;
        components.push_back(component(std::stoi(digits), 1));
        return exif::Tag(key, "Ascii", digits.size() + 1, digits, false, components);
    }

    inline exif::Tag shortTag(const std::string &key, int value)
    {
        exif::Tag::Components components;
        components.push_back(component(value, 1));
        return exif::Tag(key, "Short", 1, std::to_string(value), false, components);
    }

    // An XMP text that is a number: every index answers like the first
    inline exif::Tag xmpNumber(const std::string &key, double value)
    {
        exif::Tag::Component c;
        c.integer = static_cast<int64_t>(value);
        c.real = static_cast<float>(value);
        c.ok = true;
        exif::Tag::Components components;
        components.push_back(c);
        return exif::Tag(key, "XmpText", std::to_string(value).size(), std::to_string(value), false, components);
    }

    inline exif::Tag xmpText(const std::string &key, const std::string &text)
    {
        exif::Tag::Components components;
        components.push_back(exif::Tag::Component{});
        return exif::Tag(key, "XmpText", text.size(), text, false, components);
    }

    // An XMP sequence of texts, as a camera writes the names of the bands of a file of several: the text is
    // the items with ", " between them and the count is the number of items
    inline exif::Tag xmpSequence(const std::string &key, const std::vector<std::string> &items)
    {
        std::string text;
        exif::Tag::Components components;
        for (const auto &item : items)
        {
            text += (text.empty() ? "" : ", ") + item;
            components.push_back(exif::Tag::Component{});
        }
        return exif::Tag(key, "XmpSeq", items.size(), text, false, components);
    }

    // A reader that answers every file with the same metadata (install it with exif::ScopedMetadataReader)
    class FixedReader : public exif::IMetadataReader
    {
    public:
        explicit FixedReader(exif::ImageMetadata metadata) : metadata_(std::move(metadata)) {}

        exif::ReadResult read(const fs::path &) override
        {
            exif::ReadResult result;
            result.metadata = metadata_;
            return result;
        }

        exif::WriteResult write(const fs::path &, const exif::TagAssignments &) override
        {
            exif::WriteResult result;
            result.ok = true;
            return result;
        }

    private:
        exif::ImageMetadata metadata_;
    };
}

#endif // EXIF_TAG_BUILDERS_H
