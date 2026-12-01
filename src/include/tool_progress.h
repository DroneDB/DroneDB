/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef TOOL_PROGRESS_H
#define TOOL_PROGRESS_H

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "process_runner.h"

namespace ddb
{
    namespace tools
    {
        // The most bytes of a line that is read as a progress line. The lines come from a child
        // process that reads files of the user: a longer one is a line that cannot be read, not a
        // buffer to grow.
        inline constexpr size_t MaxProgressLineLength = 4096;

        // What a line of a tool's output is
        enum class ProgressLineKind
        {
            Other,      // not a progress line
            Progress,   // a progress line that was read
            Omitted,    // a line for programs that says nothing the output does not say in another line: it is
                        // logged like an Other one but left out of the kept output
            Unparsable, // it is meant as a progress line but cannot be read (a format that changed, a number
                        // out of its range, a line that is too long)
        };

        struct ProgressLine
        {
            ProgressLineKind kind = ProgressLineKind::Other;
            double fraction = 0.0; // 0 to 1, a finite number (Progress only)
            std::string phase;     // what the tool is doing (Progress only)

            // Whether the line stays in the output kept for error messages
            bool isKept() const { return kind != ProgressLineKind::Progress && kind != ProgressLineKind::Omitted; }

            static ProgressLine other() { return {}; }
            static ProgressLine omitted() { return {ProgressLineKind::Omitted, 0.0, {}}; }
            static ProgressLine unparsable() { return {ProgressLineKind::Unparsable, 0.0, {}}; }
            static ProgressLine progress(double fraction, std::string phase)
            {
                return {ProgressLineKind::Progress, fraction, std::move(phase)};
            }
        };

        // Reads one line of the output (without its terminator) of a tool
        using ProgressLineParser = std::function<ProgressLine(std::string_view line)>;

        // A fraction that never goes down: what comes below the highest one offered is no news
        class RisingFraction
        {
          public:
            // `fraction` when it is above everything offered so far, else nothing
            std::optional<double> offer(double fraction);

          private:
            double highest_ = -1.0;
        };

        // Sets up options for a tool that prints progress lines: each line that `parse` reads as
        // progress goes to `onProgress` and is left out of the output kept for error messages
        // (the reason a tool failed is at the end of it, behind the lines of its progress); every
        // other line, those that cannot be read included, goes to the debug log after `logPrefix`
        // (such as "[bm3d]"), and stays in that output unless `parse` says Omitted. Replaces
        // options.onOutputLine and options.omitFromOutput.
        void listenToProgressLines(process::Options &options,
                                   std::string logPrefix,
                                   ProgressLineParser parse,
                                   std::function<void(const ProgressLine &)> onProgress);

        // The part of `text` before the first space and the rest after it (spaces skipped)
        std::pair<std::string_view, std::string_view> splitWord(std::string_view text);

        // A number written as digits with at most one decimal point ("0.2500", "1", "37.5"): no
        // sign, exponent, "nan" or "inf". nullopt for anything else or a value that is not finite.
        std::optional<double> parsePlainNumber(std::string_view text);

    } // namespace tools
} // namespace ddb

#endif // TOOL_PROGRESS_H
