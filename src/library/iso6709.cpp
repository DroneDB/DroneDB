/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#include "iso6709.h"

#include <stdexcept>
#include <string>
#include <vector>

#include "logger.h"
#include "stringutil.h"

namespace ddb
{
    std::optional<Iso6709Position> parseIso6709(std::string_view text)
    {
        // Each component is a sign and the number that follows it
        std::vector<std::string> components;
        for (const char c : text)
        {
            if (c == '/' || c == '\0' || str::isAlphaChar(c))
                break;
            if (c == '+' || c == '-')
                components.emplace_back(1, c);
            else if (components.empty())
                break; // does not start with a sign
            else if (str::isDigitChar(c) || c == ',' || c == '.')
                components.back() += c;
        }

        if (components.size() < 2)
        {
            LOGD << "Invalid GPS coordinates (" << std::string(text) << ")";
            return std::nullopt;
        }

        Iso6709Position position;
        try
        {
            // std::stod stops at a second '.', where an altitude with no sign follows
            position.latitude = std::stod(components[0]);
            position.longitude = std::stod(components[1]);
            if (components.size() > 2)
                position.altitude = std::stod(components[2]);
        }
        catch (const std::logic_error &)
        {
            // not a number, or out of range
            LOGD << "Cannot parse GPS coordinates " << std::string(text);
            return std::nullopt;
        }
        return position;
    }
}
