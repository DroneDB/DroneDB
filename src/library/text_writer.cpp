/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#include "text_writer.h"

#include <cerrno>
#include <charconv>
#include <clocale>
#include <cstdio>
#include <locale>
#include <sstream>
#include <system_error>

#include "exceptions.h"
#include "mio.h"

namespace ddb
{
    namespace
    {
        constexpr size_t kFlushSize = size_t{1} << 20;

        [[noreturn]] void fail(const char *what, const fs::path &path, int systemError)
        {
            throw FSException(std::string(what) + " " + io::toUtf8(path),
                              std::error_code(systemError, std::generic_category()));
        }
    } // namespace

    void appendNumber(std::string &out, double v, int precision)
    {
        char buf[64];
#if defined(__cpp_lib_to_chars) && __cpp_lib_to_chars >= 201611L
        const auto r = std::to_chars(buf, buf + sizeof(buf), v, std::chars_format::general, precision);
        if (r.ec != std::errc())
            throw AppException("Cannot format an OBJ numeric value");
        out.append(buf, r.ptr);
#else
        const int n = std::snprintf(buf, sizeof(buf), "%.*g", precision, v);
        if (n <= 0 || static_cast<size_t>(n) >= sizeof(buf))
            throw AppException("Cannot format an OBJ numeric value");
        // %g never groups thousands; only the decimal separator can be localised.
        const char *dp = std::localeconv()->decimal_point;
        const char sep = (dp != nullptr && dp[0] != '\0') ? dp[0] : '.';
        for (int i = 0; i < n; ++i)
            if (buf[i] == sep)
                buf[i] = '.';
        out.append(buf, static_cast<size_t>(n));
#endif
    }

    void appendUInt(std::string &out, uint64_t v)
    {
        char buf[24];
        const auto r = std::to_chars(buf, buf + sizeof(buf), v);
        if (r.ec != std::errc())
            throw AppException("Cannot format an OBJ index");
        out.append(buf, r.ptr);
    }

    void appendFloat(std::string &out, float v)
    {
#if defined(__cpp_lib_to_chars) && __cpp_lib_to_chars >= 201611L
        char buf[32];
        const auto r = std::to_chars(buf, buf + sizeof(buf), v);
        if (r.ec != std::errc())
            throw AppException("Cannot format an OBJ numeric value");
        out.append(buf, r.ptr);
#else
        appendNumber(out, static_cast<double>(v), 9);
#endif
    }

    bool readNumber(const char *&at, const char *end, double &value)
    {
        const char *p = at;
        while (p != end && (*p == ' ' || *p == '\t' || *p == '\r'))
            p++;
        if (p != end && *p == '+')
            p++; // from_chars refuses it
#if defined(__cpp_lib_to_chars) && __cpp_lib_to_chars >= 201611L
        const auto r = std::from_chars(p, end, value);
        if (r.ec != std::errc())
            return false;
        at = r.ptr;
        return true;
#else
        const char *stop = p;
        while (stop != end && *stop != ' ' && *stop != '\t' && *stop != '\r')
            stop++;
        std::istringstream text(std::string(p, stop));
        text.imbue(std::locale::classic());
        if (!(text >> value))
            return false;
        at = stop;
        return true;
#endif
    }

    TextWriter::TextWriter(const fs::path &p) : path_(p)
    {
        errno = 0;
        out_.open(p, std::ios::binary | std::ios::trunc);
        const int systemError = errno;
        if (!out_.is_open())
            fail("Cannot write", path_, systemError);
        data_.reserve(kFlushSize + 4096);
    }

    void TextWriter::maybeFlush()
    {
        if (data_.size() >= kFlushSize)
            flush();
    }

    void TextWriter::flush()
    {
        if (discards())
        {
            data_.clear();
            return;
        }
        if (!data_.empty())
        {
            errno = 0;
            out_.write(data_.data(), static_cast<std::streamsize>(data_.size()));
            const int systemError = errno;
            if (!out_)
                fail("Cannot write", path_, systemError);
            data_.clear();
        }
        errno = 0;
        out_.flush();
        const int systemError = errno;
        if (!out_)
            fail("Cannot flush", path_, systemError);
    }

    void TextWriter::close()
    {
        flush();
        if (discards())
            return;
        errno = 0;
        out_.close();
        const int systemError = errno;
        if (out_.fail())
            fail("Cannot close", path_, systemError);
    }

    OutputGuard::~OutputGuard()
    {
        for (const auto &f : files_)
        {
            std::error_code ec;
            fs::remove(f, ec);
        }
    }
} // namespace ddb
