/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#include "gltf_to_obj.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>

#include "cancellation.h"
#include "exceptions.h"
#include "logger.h"
#include "mio.h"
#include "text_writer.h"

namespace ddb
{
    namespace
    {
        // Vertices or indices read from the file at once
        constexpr size_t kChunk = 64 * 1024;

        // The different values of an attribute, each with its number in the order of the first use. The values
        // are compared, so two that differ are never one.
        class DistinctValues
        {
          public:
            explicit DistinctValues(size_t width) : width_(width), slots_(size_t{1} << 12, kEmpty) {}

            size_t width() const { return width_; }
            uint32_t count() const { return count_; }

            // The number of the value (width() floats), and whether it is a new one
            std::pair<uint32_t, bool> add(const float *value)
            {
                size_t slot = slotOf(value);
                if (slots_[slot] != kEmpty)
                    return {slots_[slot], false};
                if (count_ == kMaxValues)
                    throw AppException("The glTF has too many vertices");
                if (count_ % kBlock == 0)
                    blocks_.push_back(std::make_unique<float[]>(kBlock * width_));
                std::copy_n(value, width_, blocks_.back().get() + (count_ % kBlock) * width_);
                slots_[slot] = count_++;
                // At most two thirds full
                if (static_cast<uint64_t>(count_) * 3 > static_cast<uint64_t>(slots_.size()) * 2)
                    grow();
                return {count_ - 1, true};
            }

          private:
            static constexpr uint32_t kEmpty = std::numeric_limits<uint32_t>::max();
            static constexpr uint32_t kMaxValues = kEmpty - 1;
            static constexpr uint32_t kBlock = 64 * 1024;

            const float *value(uint32_t number) const
            {
                return blocks_[number / kBlock].get() + static_cast<size_t>(number % kBlock) * width_;
            }

            // The slot that holds the value, or the empty one it belongs in
            size_t slotOf(const float *value_) const
            {
                uint64_t hash = 0x9E3779B97F4A7C15ULL;
                for (size_t i = 0; i < width_; i++)
                {
                    uint32_t bits;
                    std::memcpy(&bits, value_ + i, sizeof(bits));
                    hash = (hash ^ bits) * 0xFF51AFD7ED558CCDULL;
                    hash ^= hash >> 32;
                }
                const size_t mask = slots_.size() - 1;
                size_t slot = static_cast<size_t>(hash) & mask;
                while (slots_[slot] != kEmpty &&
                       std::memcmp(value(slots_[slot]), value_, width_ * sizeof(float)) != 0)
                    slot = (slot + 1) & mask;
                return slot;
            }

            void grow()
            {
                const size_t size = slots_.size() * 2;
                // The old table goes first: the values are enough to make the new one
                std::vector<uint32_t>().swap(slots_);
                slots_.assign(size, kEmpty);
                for (uint32_t number = 0; number < count_; number++)
                    slots_[slotOf(value(number))] = number;
            }

            size_t width_;
            uint32_t count_ = 0;
            std::vector<std::unique_ptr<float[]>> blocks_;
            std::vector<uint32_t> slots_;
        };

        // Tells the caller the fraction of the steps done
        class Meter
        {
          public:
            Meter(const std::function<void(double)> &progress, uint64_t total) : progress_(progress), total_(total) {}

            void advance(uint64_t steps)
            {
                cancel::throwIfCanceled();
                done_ += steps;
                if (progress_ && total_ > 0)
                    progress_(std::min(1.0, static_cast<double>(done_) / static_cast<double>(total_)));
            }

          private:
            const std::function<void(double)> &progress_;
            uint64_t total_;
            uint64_t done_ = 0;
        };

        // A primitive and the numbers its vertices have in the OBJ
        struct Part
        {
            gltf::Draw draw;
            size_t use = 0; // in the exported materials
            gltf::Geometry geometry;
            std::vector<uint32_t> positions;
            std::vector<uint32_t> texcoords; // empty: none
        };

        void appendValues(std::string &line, const char *keyword, const float *values, size_t count)
        {
            line += keyword;
            for (size_t i = 0; i < count; i++)
            {
                line += ' ';
                appendFloat(line, values[i]);
            }
            line += '\n';
        }

        class ObjWriter
        {
          public:
            ObjWriter(gltf::File &file, TextWriter &out, const ExportedMaterials &materials, std::vector<Part> parts,
                      Meter &meter)
                : file_(file), out_(out), materials_(materials), parts_(std::move(parts)), meter_(meter)
            {
            }

            // One attribute after the other: only one table of values is in memory at a time
            void write()
            {
                writePositions();
                writeTexcoords();
                writeFaces();
            }

          private:
            void writePositions()
            {
                const bool coloured = std::any_of(parts_.begin(), parts_.end(), [this](const Part &part) {
                    return part.geometry.coloured || materials_.uses[part.use].colour.has_value();
                });
                DistinctValues values(coloured ? 6 : 3);
                std::vector<float> positions, colours;
                for (Part &part : parts_)
                {
                    const auto primitive = file_.open(part.draw);
                    // A decoded Draco mesh may have fewer vertices than the document says
                    part.geometry.vertices = primitive->vertexCount();
                    const auto colourWidth = static_cast<size_t>(primitive->components("COLOR_0"));
                    const std::array<float, 3> fixed = materials_.uses[part.use].colour.value_or(std::array<float, 3>{1, 1, 1});
                    const auto &m = part.draw.transform;
                    part.positions.reserve(static_cast<size_t>(part.geometry.vertices));
                    for (uint64_t first = 0; first < part.geometry.vertices; first += kChunk)
                    {
                        const auto count = static_cast<size_t>(std::min<uint64_t>(kChunk, part.geometry.vertices - first));
                        primitive->readAttribute("POSITION", first, count, positions);
                        if (part.geometry.coloured)
                            primitive->readAttribute("COLOR_0", first, count, colours);
                        for (size_t i = 0; i < count; i++)
                        {
                            const double x = positions[i * 3], y = positions[i * 3 + 1], z = positions[i * 3 + 2];
                            float vertex[6];
                            for (size_t row = 0; row < 3; row++)
                            {
                                // + 0: one zero, not two
                                vertex[row] =
                                    static_cast<float>(m[row] * x + m[4 + row] * y + m[8 + row] * z + m[12 + row]) + 0.0f;
                                if (!std::isfinite(vertex[row]))
                                    throw AppException("Invalid glTF: the position of vertex " +
                                                       std::to_string(first + i) + " of a mesh is not a number");
                            }
                            if (coloured)
                                for (size_t k = 0; k < 3; k++)
                                    vertex[3 + k] = finite(part.geometry.coloured ? colours[i * colourWidth + k] : fixed[k]);
                            const auto [number, added] = values.add(vertex);
                            part.positions.push_back(number);
                            if (added)
                                appendValues(out_.buffer(), "v", vertex, values.width());
                        }
                        out_.maybeFlush();
                        meter_.advance(count);
                    }
                }
            }

            void writeTexcoords()
            {
                DistinctValues values(2);
                std::vector<float> texcoords;
                for (Part &part : parts_)
                {
                    if (!part.geometry.textured)
                        continue;
                    const auto primitive = file_.open(part.draw);
                    const auto width = static_cast<size_t>(primitive->components("TEXCOORD_0"));
                    part.texcoords.reserve(static_cast<size_t>(part.geometry.vertices));
                    for (uint64_t first = 0; first < part.geometry.vertices; first += kChunk)
                    {
                        const auto count = static_cast<size_t>(std::min<uint64_t>(kChunk, part.geometry.vertices - first));
                        primitive->readAttribute("TEXCOORD_0", first, count, texcoords);
                        for (size_t i = 0; i < count; i++)
                        {
                            // The images of a glTF start at the top, those of an OBJ at the bottom
                            const float uv[2] = {finite(texcoords[i * width]) + 0.0f,
                                                 1.0f - finite(texcoords[i * width + 1])};
                            const auto [number, added] = values.add(uv);
                            part.texcoords.push_back(number);
                            if (added)
                                appendValues(out_.buffer(), "vt", uv, 2);
                        }
                        out_.maybeFlush();
                        meter_.advance(count);
                    }
                }
            }

            void writeFaces()
            {
                std::vector<uint32_t> indices;
                for (Part &part : parts_)
                {
                    out_.buffer() += "usemtl " + materials_.uses[part.use].name + "\n";
                    const auto primitive = file_.open(part.draw);
                    part.geometry.indices = primitive->indexCount();
                    Triangles triangles(part.draw);
                    for (uint64_t first = 0; first < part.geometry.indices; first += kChunk)
                    {
                        const auto count = static_cast<size_t>(std::min<uint64_t>(kChunk, part.geometry.indices - first));
                        primitive->readIndices(first, count, indices);
                        for (const uint32_t index : indices)
                        {
                            if (index >= part.geometry.vertices)
                                throw AppException("Invalid glTF: a face names the vertex " + std::to_string(index) +
                                                   " of a mesh of " + std::to_string(part.geometry.vertices));
                            if (const auto *corners = triangles.next(index))
                                writeFace(part, *corners);
                        }
                        out_.maybeFlush();
                        meter_.advance(count);
                    }
                    std::vector<uint32_t>().swap(part.positions);
                    std::vector<uint32_t>().swap(part.texcoords);
                }
            }

            // Takes the triangles out of a list, a strip or a fan, an index at a time
            class Triangles
            {
              public:
                explicit Triangles(const gltf::Draw &draw) : mode_(draw.mode), mirrored_(draw.mirrored) {}

                // The corners of the triangle that the index completes, or null
                const std::array<uint32_t, 3> *next(uint32_t index)
                {
                    const uint64_t at = seen_++;
                    if (mode_ == 4)
                    {
                        last_[at % 3] = index;
                        return at % 3 == 2 ? turned(last_, false) : nullptr;
                    }
                    if (at < 2)
                    {
                        last_[at] = index;
                        return nullptr;
                    }
                    last_[2] = index;
                    // Every other triangle of a strip goes round the other way
                    const auto *triangle = turned(last_, mode_ == 5 && at % 2 == 1);
                    const bool flat = last_[0] == last_[1] || last_[1] == last_[2] || last_[0] == last_[2];
                    if (mode_ == 5)
                        last_[0] = last_[1];
                    last_[1] = last_[2];
                    // A strip is joined to the next one by triangles of two corners
                    return flat ? nullptr : triangle;
                }

              private:
                const std::array<uint32_t, 3> *turned(const std::array<uint32_t, 3> &corners, bool over)
                {
                    triangle_ = corners;
                    if (over != mirrored_)
                        std::swap(triangle_[1], triangle_[2]);
                    return &triangle_;
                }

                int mode_;
                bool mirrored_;
                uint64_t seen_ = 0;
                std::array<uint32_t, 3> last_{};
                std::array<uint32_t, 3> triangle_{};
            };

            void writeFace(const Part &part, const std::array<uint32_t, 3> &corners)
            {
                std::string &line = out_.buffer();
                line += 'f';
                for (const uint32_t corner : corners)
                {
                    line += ' ';
                    appendUInt(line, uint64_t{part.positions[corner]} + 1);
                    if (part.geometry.textured)
                    {
                        line += '/';
                        appendUInt(line, uint64_t{part.texcoords[corner]} + 1);
                    }
                }
                line += '\n';
            }

            // A colour or a texture coordinate that is no number does not stop a model
            static float finite(float value) { return std::isfinite(value) ? value : 0.0f; }

            gltf::File &file_;
            TextWriter &out_;
            const ExportedMaterials &materials_;
            std::vector<Part> parts_;
            Meter &meter_;
        };

        // The primitives that have triangles, with the place of each one's use among `uses`
        std::vector<Part> partsOf(gltf::File &file, std::vector<MaterialUse> &uses)
        {
            std::vector<Part> parts;
            for (const gltf::Draw &draw : file.draws())
            {
                Part part;
                part.draw = draw;
                part.geometry = file.geometry(draw);
                if (gltf::triangleCount(draw.mode, part.geometry.indices) == 0)
                    continue;
                const MaterialUse use{draw.material, part.geometry.coloured};
                const auto known = std::find(uses.begin(), uses.end(), use);
                part.use = static_cast<size_t>(known - uses.begin());
                if (known == uses.end())
                    uses.push_back(use);
                parts.push_back(std::move(part));
            }
            return parts;
        }
    } // namespace

    std::vector<MaterialUse> materialUses(gltf::File &file)
    {
        std::vector<MaterialUse> uses;
        partsOf(file, uses);
        return uses;
    }

    void writeGltfAsObj(gltf::File &file, const fs::path &objPath, const ExportedMaterials &materials,
                        const std::function<void(double)> &progress)
    {
        std::vector<MaterialUse> uses;
        std::vector<Part> parts = partsOf(file, uses);
        if (parts.empty())
            throw AppException("The glTF has no triangles");
        if (uses.size() != materials.uses.size())
            throw std::logic_error("the materials are not those of the glTF");

        uint64_t steps = 0;
        for (const Part &part : parts)
            steps += part.geometry.vertices * (part.geometry.textured ? 2 : 1) + part.geometry.indices;
        Meter meter(progress, steps);

        OutputGuard guard;
        guard.add(objPath);
        TextWriter out(objPath);
        out.buffer() += "# Converted from a glTF by DroneDB\n";
        if (!materials.mtlPath.empty())
            out.buffer() += "mtllib " + io::toUtf8(io::fromUtf8(materials.mtlPath).filename()) + "\n";
        ObjWriter(file, out, materials, std::move(parts), meter).write();
        out.close();
        guard.dismiss();
    }
} // namespace ddb
