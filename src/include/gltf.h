/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef GLTF_H
#define GLTF_H

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "fs.h"
#include "json.h"

namespace ddb
{
    struct ModelInfo;
}

// Reads glTF 2.0 files (.gltf, .glb) a part at a time: the geometry of a large model is never whole in
// memory. Only what a triangle mesh needs is read: positions, texture coordinates, colours, indices.
namespace ddb::gltf
{
    bool isGltfFile(const fs::path &file); // .gltf or .glb
    bool isGlbFile(const fs::path &file);
    bool isDataUri(const std::string &uri); // embedded content
    bool isHttpUri(const std::string &uri);

    // The JSON chunk of a .glb
    // @throws FSException, AppException
    json readGlbJson(const std::string &glb);
    // The JSON document of a .gltf or a .glb, with its basic structure checked
    // @throws FSException if the file does not exist or cannot be opened
    // @throws AppException if it is not a valid glTF
    json readDocument(const std::string &gltf);

    // Bytes that can be read from any place: a file, a part of one, or the text of a data URI (decoded as
    // it is read, so that it is not in memory twice)
    class ByteSource
    {
      public:
        virtual ~ByteSource() = default;
        virtual uint64_t size() const = 0;
        // @throws AppException when the bytes are not all there
        virtual void read(uint64_t offset, void *to, size_t count) = 0;
    };

    // The geometry of a primitive, read in chunks
    class Primitive
    {
      public:
        virtual ~Primitive() = default;
        virtual uint64_t vertexCount() const = 0;
        // The number of indices: the vertices in order for a primitive without any
        virtual uint64_t indexCount() const = 0;
        // The components of an attribute (2 to 4), 0 when the primitive does not have it
        virtual int components(const std::string &attribute) const = 0;
        // The values of `count` vertices from `first`, components() numbers for each
        virtual void readAttribute(const std::string &attribute, uint64_t first, size_t count,
                                   std::vector<float> &values) = 0;
        virtual void readIndices(uint64_t first, size_t count, std::vector<uint32_t> &indices) = 0;
    };

    // A 4 x 4 matrix, column by column as glTF writes it
    using Matrix = std::array<double, 16>;

    // A primitive of triangles at the place a node gives it
    struct Draw
    {
        size_t mesh = 0;
        size_t primitive = 0;
        int mode = 4;      // 4 triangles, 5 strip, 6 fan
        int material = -1; // -1: none
        Matrix transform{};
        // Whether the transform mirrors the mesh, which turns its faces over
        bool mirrored = false;
    };

    // What the document says of the geometry of a primitive, without reading it
    struct Geometry
    {
        uint64_t vertices = 0;
        uint64_t indices = 0;
        bool coloured = false; // has the colours of its vertices
        bool textured = false; // has a first set of texture coordinates
    };

    class File
    {
      public:
        // @throws FSException, AppException
        explicit File(const fs::path &path);
        ~File();
        File(const File &) = delete;
        File &operator=(const File &) = delete;

        const json &document() const { return document_; }
        // Why the geometry cannot be read here (glTF 1.0, a sparse accessor), empty when it can
        std::string unsupported() const;
        // The triangle primitives of the scene, one for each node that shows the mesh
        std::vector<Draw> draws() const;
        Geometry geometry(const Draw &draw) const;
        // The accessor of the positions, an empty object when there is none
        json positionsOf(const Draw &draw) const;
        // Decodes a Draco primitive whole; any other is read from the file as it is asked for
        std::unique_ptr<Primitive> open(const Draw &draw);

        // Writes the bytes of an embedded image (in a buffer view or a data URI) to `target`
        void extractImage(const json &image, const fs::path &target);

      private:
        friend class AccessorPrimitive;

        struct View
        {
            ByteSource *source = nullptr;
            uint64_t offset = 0;
            uint64_t length = 0;
            uint64_t stride = 0; // 0: the elements follow each other
        };
        // An accessor, checked against its view
        struct Accessor
        {
            View view;
            uint64_t offset = 0; // of the first element, in the source
            uint64_t stride = 0;
            uint64_t count = 0;
            int componentType = 0;
            int componentSize = 0;
            int components = 0;
            bool normalized = false;
        };

        ByteSource &buffer(size_t index);
        View view(size_t index);
        Accessor accessor(size_t index);
        const json &primitiveOf(const Draw &draw) const;

        fs::path path_;
        json document_;
        std::vector<std::unique_ptr<ByteSource>> buffers_;
    };

    // The number of triangles and the bounds of the scene. They come from the document alone (the bounds an
    // accessor of positions must state), so nothing is decoded; the box of a mesh that a node turns is the
    // box of its turned corners, which can be a little larger than the mesh. Nothing for a file without
    // triangles.
    // @throws FSException, AppException
    std::optional<ModelInfo> readModelInfo(const fs::path &path);

    // The number of triangles `indices` indices make in a mode
    uint64_t triangleCount(int mode, uint64_t indices);
} // namespace ddb::gltf

#endif // GLTF_H
