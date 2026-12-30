/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef MP4_BUILDER_H
#define MP4_BUILDER_H

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <initializer_list>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "fs.h"

// Makes the bytes of small MP4 / MOV files in code: the boxes a reader of video metadata and
// flight data looks at, with no picture or sound (the samples of a video track are whatever
// bytes the test gives, else one zero byte each).
//
//   mp4::Movie movie;
//   movie.tracks = {mp4::videoTrack(30, 90), mp4::dataTrack("djmd", "meta", "DJI meta", samples, 1.0 / 30)};
//   movie.location = "+46.8391-091.9998/";
//   mp4::write(path, movie);
namespace testutils::mp4
{
    // ─── Bytes and boxes ─────────────────────────────────────────────────────────

    inline std::string be(uint64_t value, int bytes)
    {
        std::string s;
        for (int i = bytes - 1; i >= 0; i--)
            s += static_cast<char>((value >> (i * 8)) & 0xff);
        return s;
    }
    inline std::string be16(uint64_t v) { return be(v, 2); }
    inline std::string be32(uint64_t v) { return be(v, 4); }
    inline std::string be64(uint64_t v) { return be(v, 8); }

    enum class BoxSize
    {
        Small, // 32-bit size
        Large, // 64-bit size
        ToEnd  // size 0: the box ends with what holds it
    };

    inline std::string box(const std::string &type, const std::string &payload, BoxSize size = BoxSize::Small)
    {
        if (type.size() != 4)
            throw std::logic_error("A box type has four bytes: " + type);
        if (size == BoxSize::Large)
            return be32(1) + type + be64(payload.size() + 16) + payload;
        return be32(size == BoxSize::ToEnd ? 0 : payload.size() + 8) + type + payload;
    }

    // A box that starts with a version and flags
    inline std::string fullBox(const std::string &type, const std::string &payload, int version = 0)
    {
        return box(type, be(version, 1) + be(0, 3) + payload);
    }

    // ─── What a movie holds ──────────────────────────────────────────────────────

    struct Edit
    {
        uint64_t duration = 0; // in the timescale of the movie
        int64_t mediaTime = 0; // in the timescale of the track; -1: an empty edit
        double rate = 1;
    };

    struct Track
    {
        std::string handler = "vide";
        std::string handlerName = "VideoHandler";
        bool quickTimeName = false; // the name as QuickTime writes it, with its length first
        std::string format = "avc1";
        uint32_t timescale = 30000;
        std::vector<std::string> samples;
        uint32_t sampleDuration = 1000;            // of each sample, in the timescale
        std::vector<uint32_t> sampleDurations;     // when not empty: one per sample instead
        std::vector<int32_t> compositionOffsets;   // when not empty: a ctts box, one per sample
        std::vector<Edit> edits;                   // when not empty: an elst box
        std::optional<uint64_t> creationTime;      // unix seconds; the one of the movie when not set
        uint32_t width = 0;                        // as stored, before the rotation
        uint32_t height = 0;
        int rotation = 0;                          // 0, 90, 180 or 270
        uint32_t samplesPerChunk = 1;
        bool co64 = false;                         // 64-bit chunk offsets
        bool constantSampleSize = false;           // one size in stsz (all samples must have it)
    };

    // A video track of `frames` frames of one byte
    inline Track videoTrack(double fps, size_t frames, uint32_t width = 1920, uint32_t height = 1080,
                            int rotation = 0, const std::string &format = "avc1")
    {
        Track t;
        t.format = format;
        t.sampleDuration = 1000;
        t.timescale = static_cast<uint32_t>(fps * t.sampleDuration + 0.5);
        t.samples.assign(frames, std::string(1, '\0'));
        t.width = width;
        t.height = height;
        t.rotation = rotation;
        return t;
    }

    // A track of data samples (flight data, captions, the DJI "priv" pictures) `seconds` apart
    inline Track dataTrack(const std::string &format, const std::string &handler, const std::string &handlerName,
                           std::vector<std::string> samples, double seconds = 1)
    {
        Track t;
        t.format = format;
        t.handler = handler;
        t.handlerName = handlerName;
        t.timescale = 30000;
        t.sampleDuration = static_cast<uint32_t>(seconds * t.timescale + 0.5);
        t.samples = std::move(samples);
        return t;
    }

    // A sample of a text or tx3g track: the length of the text, then the text
    inline std::string textSample(const std::string &text)
    {
        return be16(text.size()) + text;
    }

    struct Movie
    {
        uint32_t timescale = 1000;
        std::optional<uint64_t> creationTime;  // unix seconds; 0 in the file when not set
        std::optional<double> duration;        // seconds; that of the longest track when not set
        std::vector<Track> tracks;

        // User data; "" leaves it out
        std::string location;          // udta ©xyz
        std::string model;             // udta ©mdl, the text alone as DJI writes it
        std::string tool;              // ©too of the item list
        std::string cover;             // covr picture
        std::string thumbnail;         // tnal picture
        std::string quickTimeLocation; // the last of the metadata keys below, in "keys" and "ilst"
        std::vector<std::pair<std::string, std::string>> quickTimeItems; // metadata keys before it
        std::string quickTimeLocationKey = "com.apple.quicktime.location.ISO6709";

        bool moovFirst = false;        // moov before mdat
        BoxSize mdatSize = BoxSize::Small;
        BoxSize moovSize = BoxSize::Small;
    };

    // ─── Writing ─────────────────────────────────────────────────────────────────

    namespace detail
    {
        constexpr uint64_t kEpochShift = 2082844800; // from 1904-01-01 to 1970-01-01

        inline uint64_t fileTime(const std::optional<uint64_t> &unixSeconds)
        {
            return unixSeconds ? *unixSeconds + kEpochShift : 0;
        }

        inline uint64_t mediaDuration(const Track &t)
        {
            uint64_t total = 0;
            for (size_t i = 0; i < t.samples.size(); i++)
                total += t.sampleDurations.empty() ? t.sampleDuration : t.sampleDurations[i];
            return total;
        }

        inline std::string matrix(int rotation)
        {
            const uint32_t one = 0x10000, minus = 0xffff0000;
            uint32_t a = one, b = 0, c = 0, d = one;
            if (rotation == 90)
                a = 0, b = one, c = minus, d = 0;
            else if (rotation == 180)
                a = minus, d = minus;
            else if (rotation == 270)
                a = 0, b = minus, c = one, d = 0;
            return be32(a) + be32(b) + be32(0) + be32(c) + be32(d) + be32(0) + be32(0) + be32(0) + be32(0x40000000);
        }

        // A table box: the count of its entries and the entries
        inline std::string table(const std::string &type, const std::string &entries, size_t count)
        {
            return fullBox(type, be32(count) + entries);
        }

        // Runs of equal values as (count, value) pairs: stts and ctts
        inline std::string runs(const std::string &type, const std::vector<uint32_t> &values)
        {
            std::string entries;
            size_t count = 0;
            for (size_t i = 0; i < values.size();)
            {
                size_t end = i;
                while (end < values.size() && values[end] == values[i])
                    end++;
                entries += be32(end - i) + be32(values[i]);
                count++;
                i = end;
            }
            return table(type, entries, count);
        }

        inline std::string sampleTable(const Track &t, const std::vector<uint64_t> &chunkOffsets)
        {
            const std::string entry = box(t.format, be(0, 6) + be16(1));
            std::string stbl = fullBox("stsd", be32(1) + entry);

            stbl += runs("stts", t.sampleDurations.empty()
                                     ? std::vector<uint32_t>(t.samples.size(), t.sampleDuration)
                                     : t.sampleDurations);
            if (!t.compositionOffsets.empty())
                stbl += runs("ctts", std::vector<uint32_t>(t.compositionOffsets.begin(), t.compositionOffsets.end()));

            std::string stsc;
            size_t stscCount = 0;
            const size_t chunks = chunkOffsets.size();
            if (chunks > 0)
            {
                stsc = be32(1) + be32(t.samplesPerChunk) + be32(1);
                stscCount = 1;
                const size_t lastSize = t.samples.size() - (chunks - 1) * t.samplesPerChunk;
                if (lastSize != t.samplesPerChunk && chunks > 1)
                {
                    stsc += be32(chunks) + be32(lastSize) + be32(1);
                    stscCount = 2;
                }
            }
            stbl += table("stsc", stsc, stscCount);

            std::string sizes;
            if (!t.constantSampleSize)
                for (const auto &s : t.samples)
                    sizes += be32(s.size());
            const size_t constant = t.constantSampleSize && !t.samples.empty() ? t.samples.front().size() : 0;
            stbl += fullBox("stsz", be32(constant) + be32(t.samples.size()) + sizes);

            std::string offsets;
            for (const uint64_t offset : chunkOffsets)
                offsets += t.co64 ? be64(offset) : be32(offset);
            stbl += table(t.co64 ? "co64" : "stco", offsets, chunks);
            return box("stbl", stbl);
        }

        inline std::string trak(const Movie &movie, const Track &t, size_t id,
                                const std::vector<uint64_t> &chunkOffsets)
        {
            const uint64_t created = fileTime(t.creationTime ? t.creationTime : movie.creationTime);
            const uint64_t duration = mediaDuration(t);
            const uint64_t movieDuration = t.timescale ? duration * movie.timescale / t.timescale : 0;

            const std::string tkhd = fullBox("tkhd", be32(created) + be32(created) + be32(id) + be32(0) +
                                                         be32(movieDuration) + be(0, 8) + be(0, 8) +
                                                         matrix(t.rotation) + be32(uint64_t{t.width} << 16) +
                                                         be32(uint64_t{t.height} << 16));
            std::string elst;
            if (!t.edits.empty())
            {
                std::string entries;
                for (const Edit &e : t.edits)
                    entries += be32(e.duration) + be32(static_cast<uint32_t>(e.mediaTime)) +
                               be32(static_cast<uint32_t>(e.rate * 65536));
                elst = box("edts", table("elst", entries, t.edits.size()));
            }

            const std::string mdhd = fullBox("mdhd", be32(created) + be32(created) + be32(t.timescale) +
                                                         be32(duration) + be32(0));
            const std::string name = t.quickTimeName ? std::string(1, static_cast<char>(t.handlerName.size())) +
                                                           t.handlerName
                                                     : t.handlerName + '\0';
            const std::string hdlr = fullBox("hdlr", (t.quickTimeName ? "mhlr" : std::string(4, '\0')) + t.handler +
                                                         std::string(12, '\0') + name);

            return box("trak", tkhd + elst + box("mdia", mdhd + hdlr + box("minf", sampleTable(t, chunkOffsets))));
        }

        // An item of a metadata list; type 1 is UTF-8 text, 13 a JPEG
        inline std::string item(const std::string &type, const std::string &value, int valueType)
        {
            return box(type, box("data", be32(valueType) + be32(0) + value));
        }

        inline std::string userData(const Movie &m)
        {
            std::string udta;
            if (!m.location.empty())
                udta += box("\xa9" "xyz", be16(m.location.size()) + be16(0x15c7) + m.location);
            if (!m.model.empty())
                udta += box("\xa9" "mdl", m.model + std::string(4, '\0'));

            std::string items;
            if (!m.tool.empty())
                items += item("\xa9" "too", m.tool, 1);
            if (!m.cover.empty())
                items += item("covr", m.cover, 13);
            if (!m.thumbnail.empty())
                items += item("tnal", m.thumbnail, 13);
            if (!items.empty())
                udta += box("meta", be32(0) + fullBox("hdlr", be32(0) + "mdir" + "appl" + std::string(9, '\0')) +
                                        box("ilst", items));
            return udta.empty() ? udta : box("udta", udta);
        }

        inline std::string quickTimeMetadata(const Movie &m)
        {
            auto items = m.quickTimeItems;
            if (!m.quickTimeLocation.empty())
                items.emplace_back(m.quickTimeLocationKey, m.quickTimeLocation);
            if (items.empty())
                return {};
            std::string keys, list;
            for (size_t i = 0; i < items.size(); i++)
            {
                keys += be32(items[i].first.size() + 8) + "mdta" + items[i].first;
                list += item(be32(i + 1), items[i].second, 1);
            }
            return box("meta", fullBox("hdlr", be32(0) + "mdta" + std::string(13, '\0')) +
                                   fullBox("keys", be32(items.size()) + keys) + box("ilst", list));
        }

        inline std::string moov(const Movie &m, const std::vector<std::vector<uint64_t>> &chunkOffsets)
        {
            double seconds = 0;
            for (const Track &t : m.tracks)
                if (t.timescale != 0)
                    seconds = std::max(seconds, static_cast<double>(mediaDuration(t)) / t.timescale);
            if (m.duration)
                seconds = *m.duration;

            const uint64_t created = fileTime(m.creationTime);
            std::string payload = fullBox("mvhd", be32(created) + be32(created) + be32(m.timescale) +
                                                      be32(static_cast<uint64_t>(seconds * m.timescale + 0.5)) +
                                                      be32(0x10000) + be16(0x100) + std::string(10, '\0') +
                                                      matrix(0) + std::string(24, '\0') +
                                                      be32(m.tracks.size() + 1));
            for (size_t i = 0; i < m.tracks.size(); i++)
                payload += trak(m, m.tracks[i], i + 1, chunkOffsets[i]);
            return box("moov", payload + userData(m) + quickTimeMetadata(m), m.moovSize);
        }
    } // namespace detail

    // The bytes of the file: ftyp, then mdat (the samples, track after track) and moov
    inline std::string build(const Movie &movie)
    {
        const std::string ftyp = box("ftyp", std::string("isom") + be32(512) + "isom" + "mp41");

        std::string data;
        // Where each chunk starts in `data`
        std::vector<std::vector<uint64_t>> chunks(movie.tracks.size());
        for (size_t i = 0; i < movie.tracks.size(); i++)
        {
            const Track &t = movie.tracks[i];
            for (size_t s = 0; s < t.samples.size(); s++)
            {
                if (s % t.samplesPerChunk == 0)
                    chunks[i].push_back(data.size());
                data += t.samples[s];
            }
        }
        const std::string mdat = box("mdat", data, movie.mdatSize);

        // The size of moov does not depend on the offsets it holds: make it once to know where
        // mdat lands when moov comes first
        const uint64_t dataStart = ftyp.size() + (mdat.size() - data.size()) +
                                   (movie.moovFirst ? detail::moov(movie, chunks).size() : 0);
        for (auto &track : chunks)
            for (auto &offset : track)
                offset += dataStart;

        const std::string moov = detail::moov(movie, chunks);
        return movie.moovFirst ? ftyp + moov + mdat : ftyp + mdat + moov;
    }

    inline void writeBytes(const fs::path &path, const std::string &bytes)
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        if (!out)
            throw std::runtime_error("Cannot write a test video");
    }

    inline void write(const fs::path &path, const Movie &movie)
    {
        writeBytes(path, build(movie));
    }
} // namespace testutils::mp4

#endif // MP4_BUILDER_H
