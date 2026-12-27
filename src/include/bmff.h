/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef BMFF_H
#define BMFF_H

#include <cstdint>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "exceptions.h"
#include "fs.h"

/**
 * A bounded reader of ISO base media files (MP4, M4V) and QuickTime files (MOV).
 *
 * The files are uploads of users, so the reader runs only in the raster helper: its entry points
 * throw std::logic_error in any other process (gdalopen::requireUserFileOpens). Every size and
 * offset of the file is checked against what holds it before it is used.
 *
 * A structure that cannot be read is told apart from one that is absent. A file whose boxes
 * cannot be walked, or that is over a limit of the whole file, throws BmffException. A track
 * whose sample table cannot be read keeps its description and says so (Track::tableState). A bad
 * optional box (user data, edit list) leaves only its own values out.
 */
namespace ddb::bmff
{
    constexpr uint64_t kMaxMoovBytes = 64ULL * 1024 * 1024;
    constexpr size_t kMaxTracks = 64;
    constexpr uint32_t kMaxSamples = 10000000;                  // per track
    constexpr uint64_t kMaxCoverBytes = 16ULL * 1024 * 1024;

    /** The file, or one of its structures, cannot be read */
    class BmffException : public AppException
    {
        using AppException::AppException;
    };

    /** Bytes of the file */
    struct Span
    {
        uint64_t offset = 0;
        uint64_t size = 0;
    };

    /** A top-level box. size includes the header and can pass the end of a file that is cut short */
    struct Box
    {
        std::string type;
        uint64_t offset = 0;
        uint64_t headerSize = 0;
        uint64_t size = 0;
    };

    struct Sample
    {
        uint64_t offset = 0;
        uint32_t size = 0;
        double mediaTime = 0; // seconds: decode time, plus the composition offset when there is one
    };

    enum class TableState
    {
        Ok,
        Unreadable, // the sample table is damaged or in a form this reader does not read
        OverLimit   // more than kMaxSamples samples
    };

    class SampleTable;

    struct Track
    {
        uint32_t id = 0;
        std::string handler;     // "vide", "soun", "meta", "text", "sbtl", ...; "" when not stated
        std::string handlerName; // "" when not stated or not UTF-8
        std::string format;      // the format of the first sample description ("avc1", "djmd", ...)
        uint32_t timescale = 0;  // media time units per second
        double duration = 0;     // seconds of media; 0 when not stated
        std::optional<int64_t> creationTime; // unix seconds
        uint32_t width = 0;      // display size of the track header, after the rotation
        uint32_t height = 0;
        int rotation = 0;        // degrees clockwise to turn the picture to show it: 0, 90, 180, 270

        uint32_t sampleCount = 0; // as declared, also when the table cannot be read
        TableState tableState = TableState::Unreadable;
        std::string tableError;   // why the table cannot be read; "" when tableState is Ok

        // false when the edit list cannot be mapped (several media edits, a rate other than 1,
        // damaged): presentationTime then gives the media time
        bool timeMapped = true;
        double timeShift = 0; // presentation time minus media time, seconds

        /** @throws BmffException when the table cannot be read or index is not a sample of it */
        Sample sample(uint32_t index) const;

        /** The time a player shows for a media time (HTMLMediaElement.currentTime). Negative for
         * a sample that the edit list cuts off at the start */
        double presentationTime(double mediaTime) const { return mediaTime + timeShift; }

        std::shared_ptr<const SampleTable> table; // null unless tableState is Ok
    };

    /** The user data of the movie. A text is "" when absent or not UTF-8 */
    struct UserData
    {
        std::string location;          // udta ©xyz (ISO 6709)
        std::string quickTimeLocation; // ISO 6709 text of the QuickTime metadata keys (of Apple or of ffmpeg)
        std::string model;             // ©mdl
        std::string tool;              // ©too: the encoder
        std::optional<Span> cover;     // covr picture, at most kMaxCoverBytes
        std::optional<Span> thumbnail; // tnal picture, at most kMaxCoverBytes
    };

    class Movie
    {
    public:
        /**
         * @brief Reads the top-level box headers and the moov box
         * @throws BmffException when there is no whole moov box or it is over a limit
         * @throws FSException when the file cannot be opened
         */
        explicit Movie(const fs::path &path);

        const std::vector<Box> &boxes() const { return boxes_; }
        std::optional<int64_t> creationTime() const { return creationTime_; } // mvhd, unix seconds
        double duration() const { return duration_; }                         // seconds, 0 when not stated
        const std::vector<Track> &tracks() const { return tracks_; }
        /** The first track with the handler "vide"; null without one */
        const Track *videoTrack() const;
        const UserData &userData() const { return userData_; }

        /**
         * @brief The bytes of a span of the file. Not for use from two threads at once
         * @throws BmffException when the span is larger than maxBytes or passes the end of the file
         */
        std::vector<uint8_t> read(const Span &span, uint64_t maxBytes) const;

        /** The bytes of a sample of a track of this movie, with the limits of read() */
        std::vector<uint8_t> readSample(const Track &track, uint32_t index, uint64_t maxBytes) const;

    private:
        void readBoxes();
        void readInto(uint64_t offset, uint8_t *data, size_t size) const;

        mutable std::ifstream file_;
        uint64_t fileSize_ = 0;
        std::vector<Box> boxes_;
        std::optional<int64_t> creationTime_;
        double duration_ = 0;
        std::vector<Track> tracks_;
        UserData userData_;
    };
} // namespace ddb::bmff

#endif // BMFF_H
