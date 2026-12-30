/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#include "bmff.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <string_view>

#include "gdal_open_policy.h"
#include "iso6709.h"
#include "mio.h"
#include "utf8.h"

// The boxes are read along fixed paths (moov/trak/mdia/minf/stbl, moov/udta/meta/ilst), with no
// recursion: however deep a file nests its boxes, the reader goes no deeper than these paths.
namespace ddb::bmff
{
    namespace
    {
        // A fragmented recording has two top-level boxes per fragment
        constexpr size_t kMaxTopBoxes = 100000;
        constexpr size_t kMaxTextBytes = 4096;
        // Seconds from 1904-01-01, the epoch of these files, to 1970-01-01
        constexpr int64_t kEpochShift = 2082844800;

        constexpr uint32_t fourcc(const char (&s)[5])
        {
            return (static_cast<uint32_t>(static_cast<uint8_t>(s[0])) << 24) |
                   (static_cast<uint32_t>(static_cast<uint8_t>(s[1])) << 16) |
                   (static_cast<uint32_t>(static_cast<uint8_t>(s[2])) << 8) |
                   static_cast<uint32_t>(static_cast<uint8_t>(s[3]));
        }

        uint16_t be16(const uint8_t *p)
        {
            return static_cast<uint16_t>((p[0] << 8) | p[1]);
        }

        uint32_t be32(const uint8_t *p)
        {
            return (static_cast<uint32_t>(be16(p)) << 16) | be16(p + 2);
        }

        uint64_t be64(const uint8_t *p)
        {
            return (static_cast<uint64_t>(be32(p)) << 32) | be32(p + 4);
        }

        std::string fourccText(const uint8_t *p)
        {
            return std::string(reinterpret_cast<const char *>(p), 4);
        }

        // Bytes of the moov box held in memory. The integer readers expect the caller to have
        // checked holds()
        struct View
        {
            const uint8_t *data = nullptr;
            size_t size = 0;

            explicit operator bool() const { return data != nullptr; }
            bool holds(size_t offset, size_t length) const { return offset <= size && length <= size - offset; }
            uint8_t u8(size_t offset) const { return data[offset]; }
            uint16_t u16(size_t offset) const { return be16(data + offset); }
            uint32_t u32(size_t offset) const { return be32(data + offset); }
            uint64_t u64(size_t offset) const { return be64(data + offset); }
            // What starts at offset (at most length bytes of it); empty past the end
            View sub(size_t offset, size_t length = std::numeric_limits<size_t>::max()) const
            {
                if (offset > size)
                    return {};
                return {data + offset, std::min(length, size - offset)};
            }
        };

        // Calls fn(type, body) for each box of a container. false when a box header is broken:
        // the boxes after it cannot be located
        template <typename Fn>
        bool forEachBox(View parent, Fn fn)
        {
            size_t pos = 0;
            while (parent.holds(pos, 8))
            {
                const size_t left = parent.size - pos;
                uint64_t size = parent.u32(pos);
                const uint32_t type = parent.u32(pos + 4);
                size_t header = 8;
                if (size == 1)
                {
                    if (left < 16)
                        return false;
                    size = parent.u64(pos + 8);
                    header = 16;
                }
                else if (size == 0)
                {
                    size = left;
                }
                if (size < header || size > left)
                    return false;
                fn(type, parent.sub(pos + header, static_cast<size_t>(size) - header));
                pos += static_cast<size_t>(size);
            }
            return true;
        }

        // The body of the first child of a type; empty (false) without one
        View findBox(View parent, uint32_t type)
        {
            View found;
            forEachBox(parent, [&](uint32_t t, View body) {
                if (t == type && !found)
                    found = body;
            });
            return found;
        }

        // The text up to the first NUL; "" when it is not UTF-8 (the values end up in JSON)
        std::string textOf(View v)
        {
            if (!v)
                return {};
            const size_t length = std::min(v.size, kMaxTextBytes);
            const auto *end = static_cast<const uint8_t *>(std::memchr(v.data, 0, length));
            std::string s(reinterpret_cast<const char *>(v.data), end ? static_cast<size_t>(end - v.data) : length);
            return utf8::isValid(s) ? s : std::string();
        }

        // A text of the user data: a QuickTime string (16-bit length, 16-bit language, text) or,
        // as some cameras write it, the text alone
        std::string userDataText(View v)
        {
            if (v.holds(0, 4))
            {
                const size_t length = v.u16(0);
                if (length > 0 && length <= v.size - 4)
                    return textOf(v.sub(4, length));
            }
            return textOf(v);
        }

        // The value of an item of a metadata list: the payload of its data box, after the type
        // and the locale
        View itemValue(View item)
        {
            const View data = findBox(item, fourcc("data"));
            return data.holds(0, 8) ? data.sub(8) : View{};
        }

        // The children of a meta box: a full box in MP4, a plain box in QuickTime
        View metaChildren(View meta)
        {
            const bool plain = meta.holds(0, 8) && meta.u32(4) == fourcc("hdlr");
            return meta.sub(plain ? 0 : 4);
        }

        // Whether a metadata key names a location: that of Apple, or that of ffmpeg, which writes "location" and
        // one more for a language ("location-eng")
        bool isLocationKey(std::string_view key)
        {
            return key == "com.apple.quicktime.location.ISO6709" || key == "location" || key.starts_with("location-");
        }

        // The location of the QuickTime metadata: the box "keys" names the items of "ilst". The first that is a
        // position: a plain "location" can be the name of a place
        std::string quickTimeLocation(View children)
        {
            const View keys = findBox(children, fourcc("keys"));
            const View list = findBox(children, fourcc("ilst"));
            if (!keys.holds(0, 8) || !list)
                return {};
            // Both boxes are walked once each: a file can hold millions of keys and of items
            std::vector<uint32_t> named; // the indices of the location keys, ascending
            const uint32_t count = keys.u32(4);
            size_t pos = 8;
            for (uint32_t index = 1; index <= count && keys.holds(pos, 8); index++)
            {
                const size_t size = keys.u32(pos);
                if (size < 8 || !keys.holds(pos, size))
                    break;
                if (isLocationKey({reinterpret_cast<const char *>(keys.data + pos + 8), size - 8}))
                    named.push_back(index);
                pos += size;
            }
            if (named.empty())
                return {};

            std::vector<View> items(named.size());
            forEachBox(list, [&](uint32_t index, View body) { // an item is named by the key index
                const auto at = std::lower_bound(named.begin(), named.end(), index);
                if (at == named.end() || *at != index)
                    return;
                View &item = items[static_cast<size_t>(at - named.begin())];
                if (!item)
                    item = body;
            });
            for (const View &item : items)
            {
                std::string value = textOf(itemValue(item));
                if (parseIso6709(value))
                    return value;
            }
            return {};
        }

        // ─── Movie, track and edit list headers ──────────────────────────────────

        std::optional<int64_t> unixTime(uint64_t sinceEpoch1904)
        {
            // 0 is "not set"; the upper bound keeps the value of a damaged file in range
            if (sinceEpoch1904 == 0 || sinceEpoch1904 > (1ULL << 40))
                return std::nullopt;
            return static_cast<int64_t>(sinceEpoch1904) - kEpochShift;
        }

        // mvhd and mdhd start alike: creation time, modification time, timescale, duration
        struct TimeHeader
        {
            std::optional<int64_t> creationTime;
            uint32_t timescale = 0;
            double duration = 0; // seconds
        };

        TimeHeader timeHeader(View v)
        {
            TimeHeader h;
            const bool wide = v.holds(0, 1) && v.u8(0) == 1;
            if (!v.holds(0, wide ? 32 : 20))
                return h;
            h.creationTime = unixTime(wide ? v.u64(4) : v.u32(4));
            h.timescale = v.u32(wide ? 20 : 12);
            const uint64_t duration = wide ? v.u64(24) : v.u32(16);
            const uint64_t unknown = wide ? std::numeric_limits<uint64_t>::max() : std::numeric_limits<uint32_t>::max();
            if (h.timescale != 0 && duration != unknown)
                h.duration = static_cast<double>(duration) / h.timescale;
            return h;
        }

        void readTrackHeader(View v, Track &track)
        {
            const bool wide = v.holds(0, 1) && v.u8(0) == 1;
            const size_t matrix = wide ? 52 : 40;
            if (!v.holds(0, matrix + 44))
                return;
            track.creationTime = unixTime(wide ? v.u64(4) : v.u32(4));
            track.id = v.u32(wide ? 20 : 12);

            // The matrix is a, b, u, c, d, v, x, y, w: only the quarter turns are a rotation
            const auto a = static_cast<int32_t>(v.u32(matrix));
            const auto b = static_cast<int32_t>(v.u32(matrix + 4));
            const auto c = static_cast<int32_t>(v.u32(matrix + 12));
            const auto d = static_cast<int32_t>(v.u32(matrix + 16));
            if (a == 0 && d == 0 && b > 0 && c < 0)
                track.rotation = 90;
            else if (b == 0 && c == 0 && a < 0 && d < 0)
                track.rotation = 180;
            else if (a == 0 && d == 0 && b < 0 && c > 0)
                track.rotation = 270;

            track.width = v.u32(matrix + 36) >> 16; // 16.16 fixed point
            track.height = v.u32(matrix + 40) >> 16;
            if (track.rotation == 90 || track.rotation == 270)
                std::swap(track.width, track.height);
        }

        // The handler name: a C string in MP4, a length byte and the text in QuickTime
        std::string handlerName(View v)
        {
            if (v.holds(0, 1) && v.u8(0) > 0 && v.u8(0) < 32 && v.u8(0) < v.size)
                return textOf(v.sub(1, v.u8(0)));
            return textOf(v);
        }

        // Maps the edit list of a track (edts/elst) to timeShift: empty edits delay the track,
        // one media edit at rate 1 starts it at its media time
        void readEditList(View v, uint32_t movieTimescale, Track &track)
        {
            if (!v)
                return;
            const bool wide = v.holds(0, 1) && v.u8(0) == 1;
            const size_t entry = wide ? 20 : 12;
            if (!v.holds(0, 8) || v.u32(4) > (v.size - 8) / entry)
            {
                track.timeMapped = false;
                return;
            }

            uint64_t delay = 0; // in the timescale of the movie
            int64_t start = 0;  // in the timescale of the media
            int mediaEdits = 0;
            bool mappable = true;
            for (uint32_t i = 0; i < v.u32(4); i++)
            {
                const size_t at = 8 + i * entry;
                const uint64_t segment = wide ? v.u64(at) : v.u32(at);
                const int64_t mediaTime = wide ? static_cast<int64_t>(v.u64(at + 8))
                                               : static_cast<int32_t>(v.u32(at + 4));
                if (mediaTime == -1)
                {
                    if (mediaEdits == 0)
                        delay += std::min<uint64_t>(segment, 1ULL << 40);
                    continue;
                }
                mediaEdits++;
                start = mediaTime;
                if (mediaTime < 0 || v.u32(at + entry - 4) != 0x10000)
                    mappable = false;
            }

            if (!mappable || mediaEdits > 1 || track.timescale == 0 || (delay != 0 && movieTimescale == 0))
            {
                track.timeMapped = false;
                return;
            }
            track.timeShift = (delay == 0 ? 0.0 : static_cast<double>(delay) / movieTimescale) -
                              static_cast<double>(start) / track.timescale;
        }

        // ─── Sample tables ───────────────────────────────────────────────────────

        constexpr uint32_t kCheckpointStride = 64;

        // What the entries of a table of the file add up to: the samples they cover and a value
        // (bytes, or time)
        struct Totals
        {
            uint64_t samples = 0;
            uint64_t value = 0;
        };

        // The running totals of a table, kept at every 64th entry: the entry of a sample is found
        // with a binary search and at most 64 steps, and the table itself is not copied.
        // step(i) gives what entry i covers.
        struct Checkpoints
        {
            std::vector<Totals> marks;
            Totals total;

            template <typename Step>
            bool build(uint32_t entries, Step step)
            {
                constexpr uint64_t kMaxValue = 1ULL << 62;
                marks.reserve(entries / kCheckpointStride + 1);
                for (uint32_t i = 0; i < entries; i++)
                {
                    if (i % kCheckpointStride == 0)
                        marks.push_back(total);
                    const Totals s = step(i);
                    if (s.value > kMaxValue - total.value || s.samples > kMaxValue - total.samples)
                        return false;
                    total.samples += s.samples;
                    total.value += s.value;
                }
                return true;
            }

            // The entry that covers a sample (sample < total.samples) and the totals before it
            template <typename Step>
            std::pair<uint32_t, Totals> find(uint64_t sample, Step step) const
            {
                const auto after = std::upper_bound(marks.begin(), marks.end(), sample,
                                                    [](uint64_t s, const Totals &t) { return s < t.samples; });
                const size_t mark = static_cast<size_t>(after - marks.begin()) - 1;
                uint32_t entry = static_cast<uint32_t>(mark * kCheckpointStride);
                Totals before = marks[mark];
                for (;;)
                {
                    const Totals s = step(entry);
                    if (sample < before.samples + s.samples)
                        return {entry, before};
                    before.samples += s.samples;
                    before.value += s.value;
                    entry++;
                }
            }
        };

        // A full box that holds a count and that many entries: the entries, else empty
        View tableEntries(View box, size_t entrySize, uint32_t &count)
        {
            if (!box.holds(0, 8) || box.u32(4) > (box.size - 8) / entrySize)
                return {};
            count = box.u32(4);
            return box.sub(8, count * entrySize);
        }
    } // namespace

    class SampleTable
    {
    public:
        // Reads the boxes of a stbl; returns why they cannot be read, else "". The table keeps
        // the moov box alive: it reads the entries where they are.
        std::string load(View stbl, std::shared_ptr<const std::vector<uint8_t>> moov,
                         uint32_t sampleCount, uint32_t timescale)
        {
            moov_ = std::move(moov);
            count_ = sampleCount;
            timescale_ = timescale;
            if (count_ == 0)
                return {};
            if (timescale_ == 0)
                return "the track has no timescale";

            const View stsz = findBox(stbl, fourcc("stsz"));
            constantSize_ = stsz.u32(4);
            if (constantSize_ == 0)
            {
                sizes_ = stsz.sub(12);
                if (count_ > sizes_.size / 4)
                    return "the sample size table is cut short";
                bytes_.build(count_, [this](uint32_t i) { return sizeStep(i); });
            }

            offsets_ = tableEntries(findBox(stbl, fourcc("stco")), 4, chunkCount_);
            if (!offsets_)
            {
                offsets_ = tableEntries(findBox(stbl, fourcc("co64")), 8, chunkCount_);
                wideOffsets_ = true;
            }
            if (!offsets_)
                return "there are no chunk offsets";

            chunkMap_ = tableEntries(findBox(stbl, fourcc("stsc")), 12, chunkMapCount_);
            uint64_t previous = 0;
            for (uint32_t i = 0; i < chunkMapCount_; i++)
            {
                const uint64_t first = chunkMap_.u32(i * 12);
                if ((i == 0 ? first != 1 : first <= previous) || first > chunkCount_ || chunkMap_.u32(i * 12 + 4) == 0)
                    return "the sample to chunk table is damaged";
                previous = first;
            }
            if (!chunks_.build(chunkMapCount_, [this](uint32_t i) { return chunkStep(i); }) ||
                chunks_.total.samples < count_)
                return "the sample to chunk table does not cover the samples";

            times_ = tableEntries(findBox(stbl, fourcc("stts")), 8, timeCount_);
            if (!durations_.build(timeCount_, [this](uint32_t i) { return timeStep(i); }) ||
                durations_.total.samples < count_)
                return "the time table does not cover the samples";

            if (const View ctts = findBox(stbl, fourcc("ctts")))
            {
                composition_ = tableEntries(ctts, 8, compositionCount_);
                if (!composition_ || !compositionRuns_.build(compositionCount_,
                                                             [this](uint32_t i) { return compositionStep(i); }))
                    return "the composition time table is damaged";
            }
            return {};
        }

        Sample sample(uint32_t index) const
        {
            if (index >= count_)
                throw BmffException("No sample " + std::to_string(index) + " in the track");

            Sample s;
            s.size = constantSize_ != 0 ? constantSize_ : sizes_.u32(index * size_t{4});

            const auto [run, before] = chunks_.find(index, [this](uint32_t i) { return chunkStep(i); });
            const uint32_t perChunk = chunkMap_.u32(run * 12 + 4);
            const uint64_t inRun = (index - before.samples) / perChunk;
            const size_t chunk = static_cast<size_t>(chunkMap_.u32(run * 12) - 1 + inRun);
            const uint64_t chunkFirst = before.samples + inRun * perChunk;
            const uint64_t chunkOffset = wideOffsets_ ? offsets_.u64(chunk * 8) : offsets_.u32(chunk * 4);
            const uint64_t inChunk = bytesBefore(index) - bytesBefore(static_cast<uint32_t>(chunkFirst));
            if (chunkOffset > std::numeric_limits<uint64_t>::max() - inChunk)
                throw BmffException("A chunk offset is out of range");
            s.offset = chunkOffset + inChunk;

            const auto [entry, start] = durations_.find(index, [this](uint32_t i) { return timeStep(i); });
            double time = static_cast<double>(start.value +
                                              (index - start.samples) * uint64_t{times_.u32(entry * 8 + 4)});
            if (index < compositionRuns_.total.samples)
            {
                const auto shift = compositionRuns_.find(index, [this](uint32_t i) { return compositionStep(i); });
                // Unsigned in version 0 of the box, but writers put negative values there too
                time += static_cast<int32_t>(composition_.u32(shift.first * 8 + 4));
            }
            s.mediaTime = time / timescale_;
            return s;
        }

    private:
        Totals sizeStep(uint32_t i) const { return {1, sizes_.u32(i * size_t{4})}; }

        Totals chunkStep(uint32_t i) const
        {
            const uint64_t first = chunkMap_.u32(i * 12);
            const uint64_t next = i + 1 < chunkMapCount_ ? chunkMap_.u32((i + 1) * 12) : uint64_t{chunkCount_} + 1;
            return {(next - first) * chunkMap_.u32(i * 12 + 4), 0};
        }

        Totals timeStep(uint32_t i) const
        {
            const uint64_t samples = times_.u32(i * 8);
            return {samples, samples * times_.u32(i * 8 + 4)};
        }

        Totals compositionStep(uint32_t i) const { return {composition_.u32(i * 8), 0}; }

        uint64_t bytesBefore(uint32_t index) const
        {
            if (constantSize_ != 0)
                return uint64_t{constantSize_} * index;
            const uint32_t mark = index / kCheckpointStride;
            uint64_t bytes = bytes_.marks[mark].value;
            for (uint32_t i = mark * kCheckpointStride; i < index; i++)
                bytes += sizes_.u32(i * size_t{4});
            return bytes;
        }

        std::shared_ptr<const std::vector<uint8_t>> moov_;
        uint32_t count_ = 0;
        uint32_t timescale_ = 0;
        uint32_t constantSize_ = 0;
        View sizes_, offsets_, chunkMap_, times_, composition_;
        uint32_t chunkCount_ = 0, chunkMapCount_ = 0, timeCount_ = 0, compositionCount_ = 0;
        bool wideOffsets_ = false;
        Checkpoints bytes_, chunks_, durations_, compositionRuns_;
    };

    namespace
    {
        void readSampleTable(View stbl, const std::shared_ptr<const std::vector<uint8_t>> &moov, Track &track)
        {
            const View stsd = findBox(stbl, fourcc("stsd"));
            if (stsd.holds(0, 16) && stsd.u32(4) > 0)
                track.format = fourccText(stsd.data + 12);

            const View stsz = findBox(stbl, fourcc("stsz"));
            if (!stsz.holds(0, 12))
            {
                track.tableError = findBox(stbl, fourcc("stz2")) ? "compact sample sizes (stz2) are not read"
                                                                 : "there is no sample size table";
                return;
            }
            track.sampleCount = stsz.u32(8);
            if (track.sampleCount > kMaxSamples)
            {
                track.tableState = TableState::OverLimit;
                track.tableError = "more than " + std::to_string(kMaxSamples) + " samples";
                return;
            }

            auto table = std::make_shared<SampleTable>();
            track.tableError = table->load(stbl, moov, track.sampleCount, track.timescale);
            if (!track.tableError.empty())
                return;
            track.tableState = TableState::Ok;
            track.table = std::move(table);
        }

        Track readTrack(View trak, const std::shared_ptr<const std::vector<uint8_t>> &moov, uint32_t movieTimescale)
        {
            Track track;
            readTrackHeader(findBox(trak, fourcc("tkhd")), track);

            const View mdia = findBox(trak, fourcc("mdia"));
            const TimeHeader media = timeHeader(findBox(mdia, fourcc("mdhd")));
            track.timescale = media.timescale;
            track.duration = media.duration;
            if (!track.creationTime)
                track.creationTime = media.creationTime;

            const View hdlr = findBox(mdia, fourcc("hdlr"));
            if (hdlr.holds(8, 4))
                track.handler = fourccText(hdlr.data + 8);
            track.handlerName = handlerName(hdlr.sub(24));

            readSampleTable(findBox(findBox(mdia, fourcc("minf")), fourcc("stbl")), moov, track);
            readEditList(findBox(findBox(trak, fourcc("edts")), fourcc("elst")), movieTimescale, track);
            return track;
        }

        // moovOffset is where the moov payload starts in the file: the pictures are spans of it
        UserData readUserData(View moov, uint64_t moovOffset)
        {
            UserData result;
            const auto picture = [&](View item) -> std::optional<Span> {
                const View value = itemValue(item);
                if (value.size == 0 || value.size > kMaxCoverBytes)
                    return std::nullopt;
                return Span{moovOffset + static_cast<uint64_t>(value.data - moov.data), value.size};
            };

            const View udta = findBox(moov, fourcc("udta"));
            result.location = userDataText(findBox(udta, fourcc("\xa9" "xyz")));
            result.model = userDataText(findBox(udta, fourcc("\xa9" "mdl")));
            result.tool = userDataText(findBox(udta, fourcc("\xa9" "too")));

            const View udtaMeta = metaChildren(findBox(udta, fourcc("meta")));
            const View list = findBox(udtaMeta, fourcc("ilst"));
            if (const std::string tool = textOf(itemValue(findBox(list, fourcc("\xa9" "too")))); !tool.empty())
                result.tool = tool;
            if (const std::string model = textOf(itemValue(findBox(list, fourcc("\xa9" "mdl")))); !model.empty())
                result.model = model;
            result.cover = picture(findBox(list, fourcc("covr")));
            result.thumbnail = picture(findBox(list, fourcc("tnal")));

            result.quickTimeLocation = quickTimeLocation(metaChildren(findBox(moov, fourcc("meta"))));
            if (result.quickTimeLocation.empty())
                result.quickTimeLocation = quickTimeLocation(udtaMeta);
            return result;
        }
    } // namespace

    Sample Track::sample(uint32_t index) const
    {
        if (!table)
            throw BmffException("The sample table of the track cannot be read: " + tableError);
        return table->sample(index);
    }

    Movie::Movie(const fs::path &path)
    {
        gdalopen::requireUserFileOpens("video");

        std::error_code error;
        const auto size = fs::file_size(path, error);
        if (!error)
            file_.open(path, std::ios::binary);
        if (error || !file_)
            throw FSException("Cannot open " + io::toUtf8(path));
        fileSize_ = size;

        readBoxes();
        const auto box = std::find_if(boxes_.begin(), boxes_.end(), [](const Box &b) { return b.type == "moov"; });
        if (box == boxes_.end())
            throw BmffException("no moov box (an incomplete recording, or not an MP4 or MOV file)");
        if (box->size > fileSize_ - box->offset)
            throw BmffException("the moov box is cut short");
        const uint64_t payload = box->size - box->headerSize;
        if (payload > kMaxMoovBytes)
            throw BmffException("the moov box is over " + std::to_string(kMaxMoovBytes) + " bytes");

        const auto buffer = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(payload));
        const uint64_t moovOffset = box->offset + box->headerSize;
        readInto(moovOffset, buffer->data(), buffer->size());
        const std::shared_ptr<const std::vector<uint8_t>> moovBytes = buffer;
        const View moov{moovBytes->data(), moovBytes->size()};

        const TimeHeader movie = timeHeader(findBox(moov, fourcc("mvhd")));
        creationTime_ = movie.creationTime;
        duration_ = movie.duration;

        std::vector<View> traks;
        if (!forEachBox(moov, [&](uint32_t type, View body) {
                if (type == fourcc("trak"))
                    traks.push_back(body);
            }))
            throw BmffException("the moov box is damaged");
        if (traks.size() > kMaxTracks)
            throw BmffException("more than " + std::to_string(kMaxTracks) + " tracks");
        for (const View &trak : traks)
            tracks_.push_back(readTrack(trak, moovBytes, movie.timescale));

        userData_ = readUserData(moov, moovOffset);
    }

    // The headers of the top-level boxes: they are walked until one is broken or cut short
    void Movie::readBoxes()
    {
        uint64_t pos = 0;
        while (fileSize_ - pos >= 8 && boxes_.size() < kMaxTopBoxes)
        {
            uint8_t header[16];
            const uint64_t left = fileSize_ - pos;
            readInto(pos, header, static_cast<size_t>(std::min<uint64_t>(left, sizeof(header))));

            Box box{fourccText(header + 4), pos, 8, be32(header)};
            if (box.size == 1)
            {
                if (left < 16)
                    break;
                box.headerSize = 16;
                box.size = be64(header + 8);
            }
            else if (box.size == 0)
            {
                box.size = left;
            }
            if (box.size < box.headerSize)
                break;
            boxes_.push_back(box);
            if (box.size > left)
                break;
            pos += box.size;
        }
    }

    // The caller has checked that the file holds [offset, offset + size)
    void Movie::readInto(uint64_t offset, uint8_t *data, size_t size) const
    {
        file_.clear();
        file_.seekg(static_cast<std::streamoff>(offset));
        file_.read(reinterpret_cast<char *>(data), static_cast<std::streamsize>(size));
        if (!file_ || static_cast<size_t>(file_.gcount()) != size)
            throw BmffException("the file cannot be read");
    }

    const Track *Movie::videoTrack() const
    {
        const auto it = std::find_if(tracks_.begin(), tracks_.end(), [](const Track &t) { return t.handler == "vide"; });
        return it == tracks_.end() ? nullptr : &*it;
    }

    std::vector<uint8_t> Movie::read(const Span &span, uint64_t maxBytes) const
    {
        gdalopen::requireUserFileOpens("video");

        if (span.size > maxBytes)
            throw BmffException(std::to_string(span.size) + " bytes are over the limit of " +
                                std::to_string(maxBytes));
        if (span.offset > fileSize_ || span.size > fileSize_ - span.offset)
            throw BmffException("the data passes the end of the file");

        std::vector<uint8_t> data(static_cast<size_t>(span.size));
        if (!data.empty())
            readInto(span.offset, data.data(), data.size());
        return data;
    }

    std::vector<uint8_t> Movie::readSample(const Track &track, uint32_t index, uint64_t maxBytes) const
    {
        const Sample s = track.sample(index);
        return read({s.offset, s.size}, maxBytes);
    }
} // namespace ddb::bmff
