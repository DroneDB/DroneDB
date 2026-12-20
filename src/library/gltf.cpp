/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#include "gltf.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <limits>
#include <system_error>

#include <draco/compression/decode.h>
#include <draco/core/decoder_buffer.h>

#include "3d.h"
#include "deppath.h"
#include "exceptions.h"
#include "logger.h"
#include "mio.h"
#include "stringutil.h"

namespace ddb::gltf
{
    bool isGltfFile(const fs::path &file)
    {
        return io::Path(file).checkExtension({"gltf", "glb"});
    }

    bool isGlbFile(const fs::path &file)
    {
        return io::Path(file).checkExtension({"glb"});
    }

    bool isDataUri(const std::string &uri)
    {
        return uri.starts_with("data:");
    }

    bool isHttpUri(const std::string &uri)
    {
        return str::startsWithCI(uri, "http://") || str::startsWithCI(uri, "https://");
    }

    // Read and parse GLB file to extract JSON chunk
    json readGlbJson(const std::string& glbPath) {
        std::ifstream file(io::fromUtf8(glbPath), std::ios::binary);
        if (!file.is_open())
            throw FSException("Cannot open GLB file: " + glbPath);

        // GLB Header structure (12 bytes)
        struct GLBHeader {
            uint32_t magic;    // 0x46546C67 ("glTF")
            uint32_t version;  // 2
            uint32_t length;   // Total file length
        } header;

        file.read(reinterpret_cast<char*>(&header), sizeof(header));
        if (!file.good())
            throw AppException("Invalid GLB file: cannot read header");

        // Verify magic number (0x46546C67 = "glTF" in ASCII)
        if (header.magic != 0x46546C67)
            throw AppException("Invalid GLB file: incorrect magic number");

        // Verify version (should be 2)
        if (header.version != 2)
            throw AppException("Unsupported GLB version: " + std::to_string(header.version));

        // GLB Chunk structure
        struct GLBChunk {
            uint32_t chunkLength;
            uint32_t chunkType;
        } chunk;

        file.read(reinterpret_cast<char*>(&chunk), sizeof(chunk));
        if (!file.good())
            throw AppException("Invalid GLB file: cannot read chunk header");

        // First chunk should be JSON (type 0x4E4F534A)
        if (chunk.chunkType != 0x4E4F534A)
            throw AppException("Invalid GLB file: first chunk is not JSON");

        // chunk.chunkLength drives the allocation below, so it is what has to fit in the file:
        // a corrupt or hostile GLB could otherwise ask for up to 4 GiB.
        constexpr uint64_t GlbHeaderSize = 12;
        constexpr uint64_t GlbChunkHeaderSize = 8;

        std::error_code sizeErr;
        const auto fileSize = fs::file_size(io::fromUtf8(glbPath), sizeErr);
        if (sizeErr)
            throw FSException("Cannot determine size of GLB file: " + glbPath);

        if (GlbHeaderSize + GlbChunkHeaderSize + static_cast<uint64_t>(chunk.chunkLength) > fileSize)
            throw AppException("Invalid GLB file: JSON chunk length exceeds file size");

        // header.length is advisory for our purposes: some exporters overstate it while the
        // JSON chunk is intact, so the file stays usable and we only leave a trace.
        if (header.length > fileSize) {
            LOGW << "GLB " << glbPath << " declares a length of " << header.length
                 << " bytes but the file is " << fileSize;
        }

        // Read JSON data
        std::vector<char> jsonData(chunk.chunkLength);
        file.read(jsonData.data(), chunk.chunkLength);
        if (!file.good())
            throw AppException("Invalid GLB file: cannot read JSON chunk");

        // Parse JSON
        try {
            return json::parse(jsonData.begin(), jsonData.end());
        } catch (const json::exception& e) {
            throw AppException("Invalid GLB file: JSON parse error: " + std::string(e.what()));
        }
    }

    // Reads the JSON document of a .gltf (text) or .glb (JSON chunk) and checks the
    // basic glTF structure.
    // @throws FSException if the file does not exist or cannot be opened.
    // @throws AppException if it is not a valid glTF/GLB.
    json readDocument(const std::string& gltf) {
        if (!fs::exists(io::fromUtf8(gltf)))
            throw FSException(gltf + " does not exist");

        // Determine if GLTF (text JSON) or GLB (binary)
        const std::string ext = io::lowerExtension(io::fromUtf8(gltf));

        json gltfJson;

        try {
            if (ext == "gltf") {
                // Read as text JSON file
                std::ifstream file(io::fromUtf8(gltf));
                if (!file.is_open())
                    throw FSException("Cannot open GLTF file: " + gltf);

                try {
                    file >> gltfJson;
                } catch (const json::exception& e) {
                    throw AppException("Invalid GLTF file: JSON parse error: " + std::string(e.what()));
                }
            } else if (ext == "glb") {
                // Read binary GLB and extract JSON chunk
                gltfJson = readGlbJson(gltf);
            } else {
                throw AppException("File is not a GLTF or GLB: " + gltf);
            }

            // Validate basic GLTF structure
            if (!gltfJson.contains("asset")) {
                throw AppException("Invalid GLTF file: missing 'asset' property");
            }
        } catch (const AppException&) {
            throw;  // Re-throw our exceptions
        } catch (const std::exception& e) {
            throw AppException("Error reading GLTF file: " + std::string(e.what()));
        }

        return gltfJson;
    }

    namespace
    {
        constexpr size_t kCopyChunk = size_t{1} << 20;
        constexpr uint64_t kGlbHeaderBytes = 12, kGlbChunkHeaderBytes = 8;
        constexpr uint32_t kGlbBinChunk = 0x004E4942; // "BIN\0"

        constexpr const char *kDraco = "KHR_draco_mesh_compression";
        // The attributes the converters read
        constexpr std::array<const char *, 3> kAttributes = {"POSITION", "TEXCOORD_0", "COLOR_0"};

        constexpr int kTriangles = 4, kTriangleStrip = 5, kTriangleFan = 6;

        // ---- the document

        // The element `index` of the array `name` of the document
        const json &element(const json &document, const char *name, size_t index)
        {
            const auto array = document.find(name);
            if (array == document.end() || !array->is_array() || index >= array->size() || !(*array)[index].is_object())
                throw AppException("Invalid glTF: there is no element " + std::to_string(index) + " in '" + name + "'");
            return (*array)[index];
        }

        // A member that is a whole number from 0, or nothing when it is absent
        std::optional<uint64_t> whole(const json &object, const char *name)
        {
            const auto it = object.find(name);
            if (it == object.end())
                return std::nullopt;
            if (it->is_number_unsigned())
                return it->get<uint64_t>();
            // Some exporters write 12.0
            if (it->is_number())
            {
                const double value = it->get<double>();
                if (value >= 0 && value <= 9007199254740992.0 && value == std::floor(value))
                    return static_cast<uint64_t>(value);
            }
            throw AppException(std::string("Invalid glTF: '") + name + "' is not a whole number from 0");
        }

        uint64_t requiredWhole(const json &object, const char *name)
        {
            const auto value = whole(object, name);
            if (!value)
                throw AppException(std::string("Invalid glTF: '") + name + "' is missing");
            return *value;
        }

        size_t arraySize(const json &document, const char *name)
        {
            const auto it = document.find(name);
            return it != document.end() && it->is_array() ? it->size() : 0;
        }

        const json *dracoOf(const json &primitive)
        {
            const auto extensions = primitive.find("extensions");
            if (extensions == primitive.end() || !extensions->is_object())
                return nullptr;
            const auto draco = extensions->find(kDraco);
            return draco != extensions->end() && draco->is_object() ? &*draco : nullptr;
        }

        std::optional<uint64_t> attributeOf(const json &attributes, const std::string &name)
        {
            return attributes.is_object() ? whole(attributes, name.c_str()) : std::nullopt;
        }

        int modeOf(const json &primitive)
        {
            return static_cast<int>(std::min<uint64_t>(whole(primitive, "mode").value_or(kTriangles), 7));
        }

        bool isTriangleMode(int mode)
        {
            return mode == kTriangles || mode == kTriangleStrip || mode == kTriangleFan;
        }

        int componentSizeOf(uint64_t type)
        {
            switch (type)
            {
            case 5120: // BYTE
            case 5121: // UNSIGNED_BYTE
                return 1;
            case 5122: // SHORT
            case 5123: // UNSIGNED_SHORT
                return 2;
            case 5125: // UNSIGNED_INT
            case 5126: // FLOAT
                return 4;
            default:
                throw AppException("Invalid glTF: unknown component type " + std::to_string(type));
            }
        }

        int componentsOf(const std::string &type)
        {
            if (type == "SCALAR")
                return 1;
            if (type == "VEC2")
                return 2;
            if (type == "VEC3")
                return 3;
            if (type == "VEC4")
                return 4;
            throw AppException("Invalid glTF: an attribute of type '" + type + "'");
        }

        // ---- the transforms of the nodes

        constexpr Matrix kIdentity = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};

        Matrix multiply(const Matrix &a, const Matrix &b)
        {
            Matrix m{};
            for (size_t column = 0; column < 4; column++)
                for (size_t row = 0; row < 4; row++)
                    for (size_t k = 0; k < 4; k++)
                        m[column * 4 + row] += a[k * 4 + row] * b[column * 4 + k];
            return m;
        }

        template <size_t N> std::array<double, N> numbers(const json &node, const char *name, std::array<double, N> value)
        {
            const auto it = node.find(name);
            if (it == node.end())
                return value;
            if (!it->is_array() || it->size() != N)
                throw AppException(std::string("Invalid glTF: '") + name + "' of a node has not " + std::to_string(N) +
                                   " numbers");
            for (size_t i = 0; i < N; i++)
                value[i] = (*it)[i].get<double>();
            return value;
        }

        Matrix transformOf(const json &node)
        {
            if (node.contains("matrix"))
                return numbers<16>(node, "matrix", kIdentity);
            const auto t = numbers<3>(node, "translation", {0, 0, 0});
            const auto q = numbers<4>(node, "rotation", {0, 0, 0, 1});
            const auto s = numbers<3>(node, "scale", {1, 1, 1});
            const double x = q[0], y = q[1], z = q[2], w = q[3];
            return {(1 - 2 * (y * y + z * z)) * s[0], 2 * (x * y + z * w) * s[0], 2 * (x * z - y * w) * s[0], 0,
                    2 * (x * y - z * w) * s[1], (1 - 2 * (x * x + z * z)) * s[1], 2 * (y * z + x * w) * s[1], 0,
                    2 * (x * z + y * w) * s[2], 2 * (y * z - x * w) * s[2], (1 - 2 * (x * x + y * y)) * s[2], 0,
                    t[0], t[1], t[2], 1};
        }

        bool mirrors(const Matrix &m)
        {
            return m[0] * (m[5] * m[10] - m[9] * m[6]) - m[4] * (m[1] * m[10] - m[9] * m[2]) +
                       m[8] * (m[1] * m[6] - m[5] * m[2]) <
                   0;
        }

        // ---- the bytes

        class FileSource final : public ByteSource
        {
          public:
            FileSource(const fs::path &path, uint64_t start, uint64_t size) : path_(path), start_(start), size_(size)
            {
                in_.open(path, std::ios::binary);
                if (!in_.is_open())
                    throw FSException("Cannot open " + io::toUtf8(path));
            }

            uint64_t size() const override { return size_; }

            void read(uint64_t offset, void *to, size_t count) override
            {
                if (offset > size_ || count > size_ - offset)
                    throw AppException("Invalid glTF: " + io::toUtf8(path_.filename()) + " ends before its data does");
                in_.clear();
                in_.seekg(static_cast<std::streamoff>(start_ + offset));
                if (!in_.read(static_cast<char *>(to), static_cast<std::streamsize>(count)))
                    throw FSException("Cannot read " + io::toUtf8(path_));
            }

          private:
            fs::path path_;
            std::ifstream in_;
            uint64_t start_;
            uint64_t size_;
        };

        int base64Value(char c)
        {
            if (c >= 'A' && c <= 'Z')
                return c - 'A';
            if (c >= 'a' && c <= 'z')
                return c - 'a' + 26;
            if (c >= '0' && c <= '9')
                return c - '0' + 52;
            if (c == '+' || c == '-')
                return 62;
            if (c == '/' || c == '_')
                return 63;
            return -1;
        }

        // The content of a data URI, decoded as it is read. `uri` outlives the source.
        class DataUriSource final : public ByteSource
        {
          public:
            explicit DataUriSource(const std::string &uri)
            {
                const size_t comma = uri.find(',');
                if (comma == std::string::npos || !str::endsWithCI(std::string(uri, 0, comma), ";base64"))
                    throw AppException("Invalid glTF: a data URI that is not base64");
                text_ = std::string_view(uri).substr(comma + 1);
                while (!text_.empty() && text_.back() == '=')
                    text_.remove_suffix(1);
            }

            uint64_t size() const override { return static_cast<uint64_t>(text_.size()) * 6 / 8; }

            void read(uint64_t offset, void *to, size_t count) override
            {
                if (offset > size() || count > size() - offset)
                    throw AppException("Invalid glTF: a data URI ends before its data does");
                auto *out = static_cast<uint8_t *>(to);
                for (size_t done = 0; done < count;)
                {
                    // The four characters that hold the three bytes around the next one
                    const uint64_t at = offset + done;
                    const size_t group = static_cast<size_t>(at / 3) * 4;
                    uint32_t bits = 0;
                    for (size_t k = 0; k < 4; k++)
                    {
                        const int value = group + k < text_.size() ? base64Value(text_[group + k]) : 0;
                        if (value < 0)
                            throw AppException("Invalid glTF: a data URI that is not base64");
                        bits = (bits << 6) | static_cast<uint32_t>(value);
                    }
                    for (size_t k = static_cast<size_t>(at % 3); k < 3 && done < count; k++)
                        out[done++] = static_cast<uint8_t>(bits >> (16 - 8 * k));
                }
            }

          private:
            std::string_view text_;
        };

        // ---- the values

        template <typename T> T load(const uint8_t *bytes)
        {
            T value;
            std::memcpy(&value, bytes, sizeof(T));
            return value;
        }

        float component(const uint8_t *bytes, int type, bool normalized)
        {
            switch (type)
            {
            case 5120:
            {
                const auto v = static_cast<float>(load<int8_t>(bytes));
                return normalized ? std::max(v / 127.0f, -1.0f) : v;
            }
            case 5121:
            {
                const auto v = static_cast<float>(*bytes);
                return normalized ? v / 255.0f : v;
            }
            case 5122:
            {
                const auto v = static_cast<float>(load<int16_t>(bytes));
                return normalized ? std::max(v / 32767.0f, -1.0f) : v;
            }
            case 5123:
            {
                const auto v = static_cast<float>(load<uint16_t>(bytes));
                return normalized ? v / 65535.0f : v;
            }
            case 5125:
                return static_cast<float>(load<uint32_t>(bytes));
            default:
                return load<float>(bytes);
            }
        }

        // A Draco primitive, decoded whole: its format cannot be read in parts
        class DracoPrimitive final : public Primitive
        {
          public:
            DracoPrimitive(const std::vector<char> &compressed, const json &attributes)
            {
                draco::DecoderBuffer buffer;
                buffer.Init(compressed.data(), compressed.size());
                draco::Decoder decoder;
                auto decoded = decoder.DecodeMeshFromBuffer(&buffer);
                if (!decoded.ok())
                    throw AppException("Invalid glTF: a Draco mesh that cannot be decoded: " +
                                       decoded.status().error_msg_string());
                mesh_ = std::move(decoded).value();
                for (const char *name : kAttributes)
                    if (const auto id = attributeOf(attributes, name))
                        if (const auto *attribute = mesh_->GetAttributeByUniqueId(static_cast<uint32_t>(*id)))
                            attributes_.emplace_back(name, attribute);
            }

            uint64_t vertexCount() const override { return mesh_->num_points(); }
            uint64_t indexCount() const override { return static_cast<uint64_t>(mesh_->num_faces()) * 3; }

            int components(const std::string &name) const override
            {
                const auto *attribute = find(name);
                return attribute == nullptr ? 0 : attribute->num_components();
            }

            void readAttribute(const std::string &name, uint64_t first, size_t count, std::vector<float> &values) override
            {
                const auto *attribute = find(name);
                if (attribute == nullptr || first + count > vertexCount())
                    throw AppException("Invalid glTF: a Draco mesh without the data of '" + name + "'");
                const auto n = static_cast<size_t>(attribute->num_components());
                values.resize(count * n);
                for (size_t i = 0; i < count; i++)
                {
                    const draco::PointIndex point(static_cast<uint32_t>(first + i));
                    if (!attribute->ConvertValue<float>(attribute->mapped_index(point), static_cast<int8_t>(n),
                                                        values.data() + i * n))
                        throw AppException("Invalid glTF: a Draco mesh whose '" + name + "' cannot be read");
                }
            }

            void readIndices(uint64_t first, size_t count, std::vector<uint32_t> &indices) override
            {
                if (first + count > indexCount())
                    throw AppException("Invalid glTF: a Draco mesh without the indices of its faces");
                indices.resize(count);
                for (size_t i = 0; i < count; i++)
                {
                    const uint64_t at = first + i;
                    indices[i] = mesh_->face(draco::FaceIndex(static_cast<uint32_t>(at / 3)))[at % 3].value();
                }
            }

          private:
            const draco::PointAttribute *find(const std::string &name) const
            {
                for (const auto &[known, attribute] : attributes_)
                    if (name == known)
                        return attribute;
                return nullptr;
            }

            std::unique_ptr<draco::Mesh> mesh_;
            std::vector<std::pair<std::string, const draco::PointAttribute *>> attributes_;
        };
    } // namespace

    // A primitive whose data are in buffer views, read from the file as it is asked for
    class AccessorPrimitive final : public Primitive
    {
      public:
        AccessorPrimitive(File &file, const json &primitive)
        {
            const auto attributes = primitive.find("attributes");
            if (attributes != primitive.end())
                for (const char *name : kAttributes)
                    if (const auto index = attributeOf(*attributes, name))
                        attributes_.emplace_back(name, file.accessor(static_cast<size_t>(*index)));
            const auto *positions = find("POSITION");
            if (positions == nullptr || positions->components != 3)
                throw AppException("Invalid glTF: a primitive without positions");
            vertices_ = positions->count;
            for (auto &[name, accessor] : attributes_)
            {
                if (accessor.count != vertices_)
                    throw AppException("Invalid glTF: a primitive with " + std::to_string(vertices_) +
                                       " positions and " + std::to_string(accessor.count) + " values of " + name);
                // Colours and texture coordinates in whole numbers are always fractions of the largest,
                // also where an exporter forgot to say so
                if (name != "POSITION")
                    accessor.normalized = accessor.componentType != 5126;
            }
            if (const auto index = whole(primitive, "indices"))
            {
                indices_ = file.accessor(static_cast<size_t>(*index));
                if (indices_->components != 1 || indices_->componentType == 5126)
                    throw AppException("Invalid glTF: the indices of a primitive are not whole numbers");
            }
        }

        uint64_t vertexCount() const override { return vertices_; }
        uint64_t indexCount() const override { return indices_ ? indices_->count : vertices_; }

        int components(const std::string &name) const override
        {
            const auto *accessor = find(name);
            return accessor == nullptr ? 0 : accessor->components;
        }

        void readAttribute(const std::string &name, uint64_t first, size_t count, std::vector<float> &values) override
        {
            const auto *accessor = find(name);
            if (accessor == nullptr)
                throw AppException("Invalid glTF: a primitive without '" + name + "'");
            const uint64_t stride = load(*accessor, first, count);
            const auto n = static_cast<size_t>(accessor->components);
            values.resize(count * n);
            for (size_t i = 0; i < count; i++)
                for (size_t k = 0; k < n; k++)
                    values[i * n + k] =
                        component(bytes_.data() + i * stride + k * static_cast<size_t>(accessor->componentSize),
                                  accessor->componentType, accessor->normalized);
        }

        void readIndices(uint64_t first, size_t count, std::vector<uint32_t> &indices) override
        {
            indices.resize(count);
            if (!indices_)
            {
                for (size_t i = 0; i < count; i++)
                    indices[i] = static_cast<uint32_t>(first + i);
                return;
            }
            const uint64_t stride = load(*indices_, first, count);
            for (size_t i = 0; i < count; i++)
            {
                const uint8_t *at = bytes_.data() + i * stride;
                indices[i] = indices_->componentSize == 1   ? *at
                             : indices_->componentSize == 2 ? gltf::load<uint16_t>(at)
                                                            : gltf::load<uint32_t>(at);
            }
        }

      private:
        const File::Accessor *find(const std::string &name) const
        {
            for (const auto &[known, accessor] : attributes_)
                if (name == known)
                    return &accessor;
            return nullptr;
        }

        // Reads the elements into bytes_; returns the distance between two of them there
        uint64_t load(const File::Accessor &accessor, uint64_t first, size_t count)
        {
            if (first > accessor.count || count > accessor.count - first)
                throw AppException("Invalid glTF: a read past the end of an accessor");
            if (count == 0)
                return accessor.stride;
            const auto elementBytes = static_cast<uint64_t>(accessor.components * accessor.componentSize);
            bytes_.resize(static_cast<size_t>((count - 1) * accessor.stride + elementBytes));
            accessor.view.source->read(accessor.offset + first * accessor.stride, bytes_.data(), bytes_.size());
            return accessor.stride;
        }

        std::vector<std::pair<std::string, File::Accessor>> attributes_;
        std::optional<File::Accessor> indices_;
        uint64_t vertices_ = 0;
        std::vector<uint8_t> bytes_;
    };

    File::File(const fs::path &path) : path_(path), document_(readDocument(io::toUtf8(path)))
    {
        buffers_.resize(arraySize(document_, "buffers"));
    }

    File::~File() = default;

    ByteSource &File::buffer(size_t index)
    {
        const json &buffer = element(document_, "buffers", index);
        auto &source = buffers_.at(index);
        if (source)
            return *source;

        const auto uri = buffer.find("uri");
        if (uri != buffer.end() && uri->is_string())
        {
            const auto &text = uri->get_ref<const std::string &>();
            if (isDataUri(text))
                source = std::make_unique<DataUriSource>(text);
            else
            {
                const fs::path folder = path_.has_parent_path() ? path_.parent_path() : fs::path(".");
                const std::string name = deppath::normalize(text);
                const fs::path file = folder / io::fromUtf8(name);
                if (isHttpUri(text) || deppath::isAbsolute(text) || !deppath::isInside(file, folder))
                    throw AppException("The buffer '" + text.substr(0, 200) + "' is not a file next to the glTF");
                std::error_code ec;
                const auto size = fs::file_size(file, ec);
                if (ec)
                    throw FSException("Cannot read " + io::toUtf8(file) + ": " + ec.message(), ec);
                source = std::make_unique<FileSource>(file, 0, size);
            }
        }
        else
        {
            // The BIN chunk of a .glb, right after its JSON chunk
            if (index != 0 || !isGlbFile(path_))
                throw AppException("Invalid glTF: the buffer " + std::to_string(index) + " has no data");
            std::error_code ec;
            const auto fileSize = fs::file_size(path_, ec);
            if (ec)
                throw FSException("Cannot read " + io::toUtf8(path_) + ": " + ec.message(), ec);
            FileSource file(path_, 0, fileSize);
            uint32_t chunk[2] = {};
            file.read(kGlbHeaderBytes, chunk, sizeof(chunk));
            const uint64_t bin = kGlbHeaderBytes + kGlbChunkHeaderBytes + chunk[0];
            file.read(bin, chunk, sizeof(chunk));
            if (chunk[1] != kGlbBinChunk)
                throw AppException("Invalid GLB file: the second chunk is not its binary data");
            // A length past the end is an error only for the data that are not there
            const uint64_t start = bin + kGlbChunkHeaderBytes;
            source = std::make_unique<FileSource>(path_, start, std::min<uint64_t>(chunk[0], fileSize - start));
        }
        return *source;
    }

    File::View File::view(size_t index)
    {
        const json &json_ = element(document_, "bufferViews", index);
        if (const auto extensions = json_.find("extensions"); extensions != json_.end())
            for (const char *name : {"EXT_meshopt_compression", "KHR_meshopt_compression"})
                if (extensions->contains(name))
                    throw AppException(std::string("The glTF is compressed with ") + name + ", which is not supported");
        View view;
        view.source = &buffer(static_cast<size_t>(requiredWhole(json_, "buffer")));
        view.offset = whole(json_, "byteOffset").value_or(0);
        view.length = requiredWhole(json_, "byteLength");
        view.stride = whole(json_, "byteStride").value_or(0);
        if (view.offset > view.source->size() || view.length > view.source->size() - view.offset)
            throw AppException("Invalid glTF: the buffer view " + std::to_string(index) + " ends after its buffer");
        return view;
    }

    File::Accessor File::accessor(size_t index)
    {
        const json &json_ = element(document_, "accessors", index);
        const std::string name = "the accessor " + std::to_string(index);
        Accessor accessor;
        accessor.view = view(static_cast<size_t>(requiredWhole(json_, "bufferView")));
        const uint64_t componentType = requiredWhole(json_, "componentType");
        accessor.componentSize = componentSizeOf(componentType);
        accessor.componentType = static_cast<int>(componentType);
        accessor.components = componentsOf(json_.value("type", ""));
        accessor.normalized = json_.value("normalized", false);
        accessor.count = requiredWhole(json_, "count");
        const auto elementBytes = static_cast<uint64_t>(accessor.components * accessor.componentSize);
        accessor.stride = accessor.view.stride == 0 ? elementBytes : accessor.view.stride;
        const uint64_t offset = whole(json_, "byteOffset").value_or(0);
        if (accessor.stride < elementBytes || accessor.stride > 4096)
            throw AppException("Invalid glTF: " + name + " has a stride of " + std::to_string(accessor.stride));
        // Vertices are named by 32-bit numbers
        if (accessor.count >= std::numeric_limits<uint32_t>::max() * uint64_t{3})
            throw AppException("The glTF has too many vertices: " + name);
        if (accessor.count > 0 && (offset > accessor.view.length ||
                                   (accessor.count - 1) * accessor.stride + elementBytes > accessor.view.length - offset))
            throw AppException("Invalid glTF: " + name + " ends after its buffer view");
        accessor.offset = accessor.view.offset + offset;
        return accessor;
    }

    const json &File::primitiveOf(const Draw &draw) const
    {
        return element(element(document_, "meshes", draw.mesh), "primitives", draw.primitive);
    }

    json File::positionsOf(const Draw &draw) const
    {
        const auto index = attributeOf(primitiveOf(draw).value("attributes", json::object()), "POSITION");
        return index ? element(document_, "accessors", static_cast<size_t>(*index)) : json::object();
    }

    Geometry File::geometry(const Draw &draw) const
    {
        const json &primitive = primitiveOf(draw);
        const json attributes = primitive.value("attributes", json::object());
        const auto accessorOf = [&](const char *name) -> const json * {
            const auto index = attributeOf(attributes, name);
            return index ? &element(document_, "accessors", static_cast<size_t>(*index)) : nullptr;
        };
        Geometry geometry;
        if (const json *positions = accessorOf("POSITION"))
            geometry.vertices = requiredWhole(*positions, "count");
        const auto indices = whole(primitive, "indices");
        geometry.indices =
            indices ? requiredWhole(element(document_, "accessors", static_cast<size_t>(*indices)), "count")
                    : geometry.vertices;
        const json *colours = accessorOf("COLOR_0");
        geometry.coloured = colours != nullptr && componentsOf(colours->value("type", "")) >= 3;
        const json *texcoords = accessorOf("TEXCOORD_0");
        geometry.textured = texcoords != nullptr && componentsOf(texcoords->value("type", "")) >= 2;
        return geometry;
    }

    std::string File::unsupported() const
    {
        if (const std::string version = document_.at("asset").value("version", ""); !version.starts_with("2"))
            return "glTF " + version;
        for (const Draw &draw : draws())
        {
            const json &primitive = primitiveOf(draw);
            if (dracoOf(primitive) != nullptr)
                continue;
            std::vector<uint64_t> used;
            if (const auto indices = whole(primitive, "indices"))
                used.push_back(*indices);
            if (const auto attributes = primitive.find("attributes"); attributes != primitive.end())
                for (const char *name : kAttributes)
                    if (const auto index = attributeOf(*attributes, name))
                        used.push_back(*index);
            for (const uint64_t index : used)
            {
                const json &accessor = element(document_, "accessors", static_cast<size_t>(index));
                if (accessor.contains("sparse") || !accessor.contains("bufferView"))
                    return "a sparse accessor";
            }
        }
        return {};
    }

    std::vector<Draw> File::draws() const
    {
        struct Visit
        {
            size_t node;
            Matrix parent;
        };
        std::vector<Visit> stack;
        const auto push = [&stack](const json &list, const Matrix &parent) {
            if (!list.is_array())
                return;
            // The first child is on top, so the order is that of the document
            for (auto it = list.rbegin(); it != list.rend(); ++it)
                stack.push_back({it->get<size_t>(), parent});
        };

        if (arraySize(document_, "scenes") > 0)
        {
            const json &scene = element(document_, "scenes", static_cast<size_t>(whole(document_, "scene").value_or(0)));
            push(scene.value("nodes", json::array()), kIdentity);
        }
        else
        {
            // Without scenes, the nodes that are no child of another
            std::vector<bool> child(arraySize(document_, "nodes"), false);
            for (size_t i = 0; i < child.size(); i++)
                for (const auto &c : element(document_, "nodes", i).value("children", json::array()))
                    if (c.get<size_t>() < child.size())
                        child[c.get<size_t>()] = true;
            json roots = json::array();
            for (size_t i = 0; i < child.size(); i++)
                if (!child[i])
                    roots.push_back(i);
            push(roots, kIdentity);
        }

        std::vector<Draw> draws;
        std::vector<bool> seen(arraySize(document_, "nodes"), false);
        while (!stack.empty())
        {
            const Visit visit = stack.back();
            stack.pop_back();
            const json &node = element(document_, "nodes", visit.node);
            // A node has one parent: a file where one has more (or is its own ancestor) is not a tree
            if (seen[visit.node])
            {
                LOGW << "The glTF " << io::toUtf8(path_.filename()) << " names the node " << visit.node
                     << " more than once: it is read once";
                continue;
            }
            seen[visit.node] = true;
            const Matrix transform = multiply(visit.parent, transformOf(node));
            if (const auto mesh = whole(node, "mesh"))
            {
                const json &primitives =
                    element(document_, "meshes", static_cast<size_t>(*mesh)).value("primitives", json::array());
                for (size_t i = 0; i < primitives.size(); i++)
                {
                    if (!primitives[i].is_object() || !isTriangleMode(modeOf(primitives[i])))
                        continue;
                    Draw draw;
                    draw.mesh = static_cast<size_t>(*mesh);
                    draw.primitive = i;
                    draw.mode = modeOf(primitives[i]);
                    if (const auto material = whole(primitives[i], "material"))
                        draw.material = static_cast<int>(std::min<uint64_t>(*material, std::numeric_limits<int>::max()));
                    draw.transform = transform;
                    draw.mirrored = mirrors(transform);
                    draws.push_back(draw);
                }
            }
            if (const auto children = node.find("children"); children != node.end())
                push(*children, transform);
        }
        return draws;
    }

    std::unique_ptr<Primitive> File::open(const Draw &draw)
    {
        const json &primitive = primitiveOf(draw);
        const json *compressed = dracoOf(primitive);
        if (compressed == nullptr)
            return std::make_unique<AccessorPrimitive>(*this, primitive);

        const View data = view(static_cast<size_t>(requiredWhole(*compressed, "bufferView")));
        std::vector<char> bytes(static_cast<size_t>(data.length));
        data.source->read(data.offset, bytes.data(), bytes.size());
        auto decoded = std::make_unique<DracoPrimitive>(bytes, compressed->value("attributes", json::object()));
        if (decoded->components("POSITION") != 3)
            throw AppException("Invalid glTF: a Draco mesh without positions");
        return decoded;
    }

    void File::extractImage(const json &image, const fs::path &target)
    {
        std::unique_ptr<DataUriSource> embedded;
        View data;
        if (const auto index = whole(image, "bufferView"))
            data = view(static_cast<size_t>(*index));
        else
        {
            embedded = std::make_unique<DataUriSource>(image.at("uri").get_ref<const std::string &>());
            data.source = embedded.get();
            data.length = embedded->size();
        }

        std::ofstream out(target, std::ios::binary | std::ios::trunc);
        std::vector<char> chunk(static_cast<size_t>(std::min<uint64_t>(data.length, kCopyChunk)));
        for (uint64_t done = 0; done < data.length && out;)
        {
            const auto count = static_cast<size_t>(std::min<uint64_t>(data.length - done, chunk.size()));
            data.source->read(data.offset + done, chunk.data(), count);
            out.write(chunk.data(), static_cast<std::streamsize>(count));
            done += count;
        }
        out.close();
        if (!out)
            throw FSException("Cannot write " + io::toUtf8(target), std::error_code(errno, std::generic_category()));
    }

    uint64_t triangleCount(int mode, uint64_t indices)
    {
        if (mode == kTriangles)
            return indices / 3;
        return isTriangleMode(mode) && indices >= 3 ? indices - 2 : 0;
    }

    std::optional<ModelInfo> readModelInfo(const fs::path &path)
    {
        try
        {
            const File file(path);
            ModelInfo info;
            info.minX = info.minY = info.minZ = std::numeric_limits<double>::max();
            info.maxX = info.maxY = info.maxZ = std::numeric_limits<double>::lowest();
            bool bounded = true;
            for (const Draw &draw : file.draws())
            {
                info.faceCount += triangleCount(draw.mode, file.geometry(draw).indices);
                const json positions = file.positionsOf(draw);
                const json low = positions.value("min", json::array()), high = positions.value("max", json::array());
                if (low.size() != 3 || high.size() != 3)
                {
                    bounded = false;
                    continue;
                }
                for (int corner = 0; corner < 8; corner++)
                {
                    double p[3];
                    for (size_t k = 0; k < 3; k++)
                        p[k] = ((corner >> k) & 1 ? high : low)[k].get<double>();
                    const auto &m = draw.transform;
                    const auto at = [&](size_t row) { return m[row] * p[0] + m[4 + row] * p[1] + m[8 + row] * p[2] + m[12 + row]; };
                    info.minX = std::min(info.minX, at(0));
                    info.maxX = std::max(info.maxX, at(0));
                    info.minY = std::min(info.minY, at(1));
                    info.maxY = std::max(info.maxY, at(1));
                    info.minZ = std::min(info.minZ, at(2));
                    info.maxZ = std::max(info.maxZ, at(2));
                }
            }
            if (info.faceCount == 0)
                return std::nullopt;
            info.hasBounds = bounded && info.minX <= info.maxX;
            return info;
        }
        catch (const json::exception &e)
        {
            throw AppException("Invalid glTF: " + std::string(e.what()));
        }
    }
} // namespace ddb::gltf
