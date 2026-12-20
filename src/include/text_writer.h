/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef TEXT_WRITER_H
#define TEXT_WRITER_H

#include <cstdint>
#include <fstream>
#include <string>
#include <vector>

#include "fs.h"

namespace ddb
{
    // What the streaming converters read and write model files with: numbers that do not depend on
    // the locale, a buffered file that reports a failed write, and the removal of a partial output.

    // The value with `precision` significant digits
    // @throws AppException
    void appendNumber(std::string &out, double v, int precision);
    void appendUInt(std::string &out, uint64_t v);
    // The shortest text that reads back as the same float
    void appendFloat(std::string &out, float v);

    // Reads the number at `at` (after blanks) and moves `at` past it; false, with `at` unchanged, when there is
    // none. `end` is the end of the text.
    bool readNumber(const char *&at, const char *end, double &value);

    // A text file written through a buffer: the caller appends to buffer() and calls maybeFlush().
    // Every failure is an FSException with the error of the system (a full device is retried).
    class TextWriter
    {
      public:
        // Writes nothing anywhere: for a converter run for its result alone
        TextWriter() = default;
        explicit TextWriter(const fs::path &p);

        std::string &buffer() { return data_; }
        void maybeFlush();
        void flush();
        void close();

      private:
        bool discards() const { return path_.empty(); }

        fs::path path_;
        std::ofstream out_;
        std::string data_;
    };

    // Removes the files added to it unless dismissed (the partial outputs of a failed conversion)
    class OutputGuard
    {
      public:
        OutputGuard() = default;
        OutputGuard(const OutputGuard &) = delete;
        OutputGuard &operator=(const OutputGuard &) = delete;
        ~OutputGuard();

        void add(const fs::path &p) { files_.push_back(p); }
        void dismiss() { files_.clear(); }

      private:
        std::vector<fs::path> files_;
    };
} // namespace ddb

#endif // TEXT_WRITER_H
