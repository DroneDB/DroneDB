/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef GLTF_TO_OBJ_H
#define GLTF_TO_OBJ_H

#include <array>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "fs.h"
#include "gltf.h"

namespace ddb
{
    // What the triangles that use a material have to say to its export: an OBJ has one kind of vertex, so a
    // part without vertex colours next to parts with them needs the colour of its material on its vertices
    struct MaterialUse
    {
        int material = -1; // of the glTF, -1: none
        bool vertexColours = false;
        bool operator==(const MaterialUse &) const = default;
    };

    struct ExportedMaterials
    {
        struct Use
        {
            std::string name; // in the MTL
            // The colour of every vertex of a part that has none of its own, when the OBJ has vertex colours
            std::optional<std::array<float, 3>> colour;
        };
        std::string mtlPath;
        std::vector<Use> uses; // in the order asked for
    };

    /**
     * @brief Writes a glTF as an OBJ without ever holding its geometry in memory.
     *
     * The vertices are read from the file a chunk at a time and written once for each different value: equal
     * positions of different parts are one vertex of the OBJ, so that the model stays connected for the tools
     * that simplify it. What is in memory is the table of the different values of one attribute and the number
     * each vertex got: from 8 to 40 bytes for each vertex, less than the vertex takes in the file. A Draco
     * primitive is decoded whole, one at a time.
     *
     * Written: positions at the place the nodes give them, the colours of the vertices, the first set of
     * texture coordinates, the triangles (strips and fans taken apart). Points and lines are left out, and so
     * are normals: bm3d and Obj2Tiles do not use them.
     *
     * @param file The glTF, one that gltf::File supports
     * @param objPath The OBJ to write; `mtlPath` of `materials` is next to it
     * @param materials What exportGltfMaterials made of materialUses(file)
     * @param progress Told the fraction done, rising
     * @throws AppException for a glTF that is not valid or has no triangles, FSException
     */
    void writeGltfAsObj(gltf::File &file, const fs::path &objPath, const ExportedMaterials &materials,
                        const std::function<void(double)> &progress = {});

    // The different uses of the materials by the triangles of the file, in the order of their first use
    std::vector<MaterialUse> materialUses(gltf::File &file);
} // namespace ddb

#endif // GLTF_TO_OBJ_H
