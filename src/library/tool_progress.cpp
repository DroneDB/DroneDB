/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#include "tool_progress.h"

#include <charconv>
#include <cmath>
#include <utility>

#include "logger.h"

namespace ddb
{
    namespace tools
    {

        std::optional<double> RisingFraction::offer(double fraction)
        {
            if (!(fraction > highest_)) return std::nullopt;
            highest_ = fraction;
            return fraction;
        }

        void listenToProgressLines(process::Options &options,
                                   std::string logPrefix,
                                   ProgressLineParser parse,
                                   std::function<void(const ProgressLine &)> onProgress)
        {
            const std::string prefix = std::move(logPrefix) + " ";
            options.onOutputLine = [prefix, parse, onProgress](const std::string &line)
            {
                const ProgressLine read = parse(line);
                if (read.kind == ProgressLineKind::Progress)
                {
                    if (onProgress) onProgress(read);
                    return;
                }
                LOGD << prefix << line;
            };
            options.omitFromOutput = [parse](const std::string &line)
            { return parse(line).kind == ProgressLineKind::Progress; };
        }

        std::pair<std::string_view, std::string_view> splitWord(std::string_view text)
        {
            const auto end = text.find(' ');
            if (end == std::string_view::npos) return {text, {}};
            const auto word = text.substr(0, end);
            auto rest = text.substr(end);
            while (!rest.empty() && rest.front() == ' ') rest.remove_prefix(1);
            return {word, rest};
        }

        std::optional<double> parsePlainNumber(std::string_view text)
        {
            if (text.empty()) return std::nullopt;
            size_t points = 0;
            for (const char c : text)
            {
                if (c == '.')
                    ++points;
                else if (c < '0' || c > '9')
                    return std::nullopt;
            }
            if (points > 1 || text.front() == '.' || text.back() == '.') return std::nullopt;

            double value = 0.0;
            const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
            if (error != std::errc() || end != text.data() + text.size() || !std::isfinite(value))
                return std::nullopt;
            return value;
        }

    } // namespace tools
} // namespace ddb
