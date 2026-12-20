/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// The conversion of the models bm3d and Obj2Tiles do not read (glTF, STL) to OBJ

#include <assimp/config.h>
#include <assimp/GltfMaterial.h>
#include <assimp/postprocess.h>
#include <assimp/scene.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <assimp/Exporter.hpp>
#include <assimp/Importer.hpp>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "../../vendor/base64/base64.h"
#include "3d.h"
#include "gltf.h"
#include "gltf_to_obj.h"
#include "stringutil.h"
#include "logger.h"
#include "exceptions.h"

// libktx + stb_image_write for KTX2->PNG conversion
#include <ktx.h>

#ifndef NXCONV_STB_IMAGE_WRITE_IMPLEMENTATION
#define NXCONV_STB_IMAGE_WRITE_IMPLEMENTATION
#endif
#ifdef NXCONV_STB_IMAGE_WRITE_IMPLEMENTATION
#define STB_IMAGE_WRITE_IMPLEMENTATION
#endif
#include "stb_image_write.h"
#include "mio.h"

namespace fs = std::filesystem;

namespace ddb {

/**
 * @brief stbi_write_png to a path. stb opens a file name with fopen, which reads it in the
 * ANSI code page on Windows (mio.h, "Path encoding"): the PNG goes through a stream instead.
 * Like stbi_write_png, returns 0 when the file cannot be created or the image encoded.
 */
static int writePng(const fs::path& file, int w, int h, int comp, const void* data, int stride) {
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    if (!out)
        return 0;
    return stbi_write_png_to_func(
        [](void* context, void* bytes, int size) {
            static_cast<std::ofstream*>(context)->write(static_cast<const char*>(bytes), size);
        },
        &out, w, h, comp, data, stride);
}

/** @brief Check if the scene contains vertex color data */
static bool sceneHasVertexColors(const aiScene* s) {
    if (!s)
        return false;
    for (unsigned m = 0; m < s->mNumMeshes; ++m) {
        if (s->mMeshes[m]->mColors[0])
            return true;
    }
    return false;
}

/** @brief The name the OBJ exporter gives a material: its own, or "$Material_<index>" without one */
static std::string materialName(const aiScene* s, unsigned index) {
    aiString name;
    if (s->mMaterials[index]->Get(AI_MATKEY_NAME, name) == AI_SUCCESS)
        return std::string(name.data, name.length);
    return "$Material_" + std::to_string(index);
}

/**
 * @brief Adds to the scene a copy of a material, under its name followed by "_white" (and a
 * number when another material has that name)
 * @return The index of the copy
 */
static unsigned addMaterialCopy(aiScene* s, unsigned index) {
    std::set<std::string> names;
    for (unsigned m = 0; m < s->mNumMaterials; ++m)
        names.insert(materialName(s, m));
    const std::string base = materialName(s, index) + "_white";
    std::string name = base;
    for (unsigned n = 2; names.count(name); ++n)
        name = base + "_" + std::to_string(n);

    auto* copy = new aiMaterial();
    aiMaterial::CopyPropertyList(copy, s->mMaterials[index]);
    const aiString copyName(name);
    copy->AddProperty(&copyName, AI_MATKEY_NAME);

    auto** materials = new aiMaterial*[s->mNumMaterials + 1];
    std::copy(s->mMaterials, s->mMaterials + s->mNumMaterials, materials);
    materials[s->mNumMaterials] = copy;
    delete[] s->mMaterials;
    s->mMaterials = materials;
    return s->mNumMaterials++;
}

/**
 * @brief Gives vertex colours to the meshes without any, when other meshes of the scene have some
 *
 * The exporters write a colour for every vertex of the file once one mesh has colours: the OBJ
 * exporter writes black ("v x y z 0 0 0") for the vertices of a mesh without, the PLY exporter
 * nothing or garbage. A part with no vertex colours of a glTF next to parts with (a glass cover
 * among coloured dishes) was black in every viewer of the build.
 *
 * Such a mesh gets the diffuse colour of its material as the colour of each vertex, and its
 * material a white diffuse colour (a copy of the material when a mesh with vertex colours uses it
 * too). The part looks the same to the viewers that multiply the vertex colour by the colour of
 * the material (glTF, the 3D Tiles that Obj2Tiles writes), to those in which the vertex colour
 * replaces that of the material (bm3d) and in a PLY, which has no material. Opacity and textures
 * stay in the material; meshes with their own vertex colours are not changed.
 */
static void colourMeshesWithoutVertexColours(aiScene* s) {
    if (!sceneHasVertexColors(s))
        return;

    // Materials used by meshes with vertex colours keep their diffuse colour
    std::set<unsigned> materialsOfColouredMeshes;
    for (unsigned m = 0; m < s->mNumMeshes; ++m)
        if (s->mMeshes[m]->mColors[0])
            materialsOfColouredMeshes.insert(s->mMeshes[m]->mMaterialIndex);

    // A material of meshes without vertex colours: its diffuse colour, read before it is made white,
    // and the material (itself or its copy) with the white diffuse colour these meshes now use
    struct Whitened {
        aiColor4D diffuse;
        unsigned material;
    };
    std::map<unsigned, Whitened> whitened;

    for (unsigned m = 0; m < s->mNumMeshes; ++m) {
        aiMesh* mesh = s->mMeshes[m];
        if (mesh->mColors[0])
            continue;

        aiColor4D colour(1, 1, 1, 1);
        if (mesh->mMaterialIndex < s->mNumMaterials) {
            const unsigned source = mesh->mMaterialIndex;
            auto it = whitened.find(source);
            if (it == whitened.end()) {
                aiColor4D diffuse(1, 1, 1, 1);
                const bool hasDiffuse =
                    s->mMaterials[source]->Get(AI_MATKEY_COLOR_DIFFUSE, diffuse) == AI_SUCCESS;
                unsigned target = source;
                if (hasDiffuse) {
                    if (materialsOfColouredMeshes.count(source))
                        target = addMaterialCopy(s, source);
                    const aiColor4D whiteDiffuse(1, 1, 1, diffuse.a);
                    s->mMaterials[target]->AddProperty(&whiteDiffuse, 1, AI_MATKEY_COLOR_DIFFUSE);
                }
                it = whitened.emplace(source, Whitened{diffuse, target}).first;
            }
            colour = it->second.diffuse;
            mesh->mMaterialIndex = it->second.material;
        }

        mesh->mColors[0] = new aiColor4D[mesh->mNumVertices];
        std::fill_n(mesh->mColors[0], mesh->mNumVertices, aiColor4D(colour.r, colour.g, colour.b, 1));
    }
}

/** The mask that cuts out every texel of a texture: one black texel, read by its luminance (it is opaque) */
static constexpr const char* FullCutoutMaskName = "ddb-full-cutout-mask.png";

/** The alpha a texture of a material needs for a texel to be kept, which bm3d tests at half */
static constexpr float CutoutThreshold = 0.5f;

/**
 * @brief Gives the textures that glTF draws with an alpha test or blends an opacity texture, which the OBJ
 * exporter writes as `map_d`
 *
 * bm3d cuts a texture out where the image `map_d` names is transparent, at half: by the alpha of the
 * texture itself when `map_d` names the texture of `map_Kd`, by the luminance of an opaque mask. It
 * cannot blend. glTF keeps a texel of a material whose alphaMode is MASK when the alpha of its base colour
 * (that of the texture times that of the factor) is at least alphaCutoff (0.5 by default), and blends
 * one of a BLEND material. The exporter wrote no `map_d` for either, so the texels a mask cuts out (the
 * background of a gold leaf decal) covered what lies behind them.
 *
 * - A textured MASK material: the texture needs an alpha of alphaCutoff / factor alpha. When that is at
 *   most 1, `map_d` names the texture of the material: the cut is at half, which is the threshold of the
 *   usual factor of 1 and cutoff of 0.5 (another threshold is drawn at half: the texture is not decoded
 *   in this process). When it is more than 1 (the factor alone is below the cutoff), no texel is kept:
 *   `map_d` names a black mask. A cutoff of 0 or less keeps every texel: no `map_d`. The opacity of the
 *   material becomes 1, since what the mask keeps is drawn opaque.
 * - A textured BLEND material: `map_d` names its texture, so blending is drawn as a cutout at half: the
 *   texels that are mostly transparent are left out, the others drawn opaque. Its opacity (the alpha of
 *   its factor, written as `d`) is kept.
 * - An untextured material, or an OPAQUE one, is not changed: bm3d cuts out textures only.
 *
 * Obj2Tiles reads no `map_d`, so the 3D Tiles are the same as without it.
 */
static void cutOutAlphaTestedTextures(aiScene* s, const fs::path& outputDir) {
    bool fullMaskWritten = false;
    for (unsigned m = 0; m < s->mNumMaterials; ++m) {
        aiMaterial* material = s->mMaterials[m];
        aiString mode;
        if (material->Get(AI_MATKEY_GLTF_ALPHAMODE, mode) != AI_SUCCESS)
            continue;
        const std::string alphaMode(mode.data, mode.length);
        const bool masked = alphaMode == "MASK";
        if (!masked && alphaMode != "BLEND")
            continue;

        aiString texture;
        const bool textured = material->Get(AI_MATKEY_TEXTURE_DIFFUSE(0), texture) == AI_SUCCESS &&
                              texture.length > 0;

        float factorAlpha = 1.0f;
        material->Get(AI_MATKEY_OPACITY, factorAlpha);

        if (!masked) {
            if (textured)
                material->AddProperty(&texture, AI_MATKEY_TEXTURE_OPACITY(0));
            continue;
        }

        const float opaque = 1.0f;
        material->AddProperty(&opaque, 1, AI_MATKEY_OPACITY);

        float cutoff = CutoutThreshold;
        material->Get(AI_MATKEY_GLTF_ALPHACUTOFF, cutoff);
        if (!textured || cutoff <= 0.0f)
            continue;

        // The alpha of the texture that keeps a texel: alpha * factorAlpha >= cutoff
        if (factorAlpha > 0.0f && cutoff <= factorAlpha) {
            const float threshold = cutoff / factorAlpha;
            if (std::abs(threshold - CutoutThreshold) > 1e-3f) {
                LOGD << "The texture of material " << materialName(s, m) << " is cut out at an alpha of "
                     << CutoutThreshold << " instead of " << threshold;
            }
            material->AddProperty(&texture, AI_MATKEY_TEXTURE_OPACITY(0));
            continue;
        }

        if (!fullMaskWritten) {
            fs::create_directories(outputDir);
            const unsigned char black = 0;
            if (!writePng(outputDir / FullCutoutMaskName, 1, 1, 1, &black, 1))
                throw AppException("Cannot write the cutout mask in " + io::toUtf8(outputDir));
            fullMaskWritten = true;
        }
        const aiString mask(FullCutoutMaskName);
        material->AddProperty(&mask, AI_MATKEY_TEXTURE_OPACITY(0));
    }
}

/**
 * @brief Extract embedded textures from the scene and save them to disk
 *
 * @param scene The Assimp scene containing embedded textures
 * @param outputDir Directory where textures will be saved
 * @param textureMap Output map from texture index to saved filename
 */
static void extractEmbeddedTextures(const aiScene* scene,
                                    const fs::path& outputDir,
                                    std::map<int, std::string>& textureMap) {
    if (!scene || !scene->HasTextures())
        return;

    LOGD << "Extracting embedded textures to " << io::toUtf8(outputDir);

    fs::create_directories(outputDir);

    for (unsigned int i = 0; i < scene->mNumTextures; ++i) {
        const aiTexture* tex = scene->mTextures[i];
        if (!tex)
            continue;

        // Generate output filename
        std::string filename;
        if (tex->mHeight == 0) {
            // Compressed texture, use format hint as extension
            std::string formatHint = tex->achFormatHint;
            if (formatHint.empty())
                formatHint = "png";
            filename = "texture_" + std::to_string(i) + "." + formatHint;
        } else {
            // Uncompressed ARGB texture, save as PNG
            filename = "texture_" + std::to_string(i) + ".png";
        }

        fs::path texturePath = outputDir / io::fromUtf8(filename);

        try {
            if (tex->mHeight == 0) {
                // Compressed format - write directly
                std::ofstream out(texturePath, std::ios::binary);
                if (!out) {
                    LOGW << "Failed to write texture: " << io::toUtf8(texturePath);
                    continue;
                }
                out.write(reinterpret_cast<const char*>(tex->pcData), tex->mWidth);
                out.close();
                LOGD << "Extracted compressed texture: " << filename << " (" << tex->mWidth << " bytes)";
            } else {
                // Uncompressed ARGB8888 format - convert to PNG
                std::vector<unsigned char> rgba(tex->mWidth * tex->mHeight * 4);
                for (unsigned int y = 0; y < tex->mHeight; ++y) {
                    for (unsigned int x = 0; x < tex->mWidth; ++x) {
                        const aiTexel& texel = tex->pcData[y * tex->mWidth + x];
                        size_t idx = (y * tex->mWidth + x) * 4;
                        rgba[idx + 0] = texel.r;
                        rgba[idx + 1] = texel.g;
                        rgba[idx + 2] = texel.b;
                        rgba[idx + 3] = texel.a;
                    }
                }

                if (!writePng(texturePath, tex->mWidth, tex->mHeight,
                              4, rgba.data(), tex->mWidth * 4)) {
                    LOGW << "Failed to write PNG texture: " << io::toUtf8(texturePath);
                    continue;
                }
                LOGD << "Extracted uncompressed texture: " << filename
                     << " (" << tex->mWidth << "x" << tex->mHeight << ")";
            }

            textureMap[i] = filename;
        } catch (const std::exception& e) {
            LOGW << "Exception extracting texture " << i << ": " << e.what();
        }
    }
}


/**
 * @brief Convert a KTX2 texture file to PNG format
 *
 * @param ktxPath Path to the input KTX2 file
 * @param pngPath Path to the output PNG file
 * @throws AppException if conversion fails
 */
static void convertKtx2ToPng(const fs::path& ktxPath, const fs::path& pngPath) {
    LOGD << "[ktx2->png] " << ktxPath << " -> " << pngPath;

    ktxTexture* base = nullptr;
    KTX_error_code rc = ktxTexture_CreateFromNamedFile(io::toUtf8(ktxPath).c_str(),
                                                       KTX_TEXTURE_CREATE_LOAD_IMAGE_DATA_BIT,
                                                       &base);
    if (rc != KTX_SUCCESS || !base) {
        throw AppException("ktxTexture_CreateFromNamedFile failed for " + io::toUtf8(ktxPath));
    }

    // If KTX2 (BasisU), transcode to RGBA8
    if (base->classId == ktxTexture2_c) {
        ktxTexture2* tex2 = reinterpret_cast<ktxTexture2*>(base);
        if (ktxTexture2_NeedsTranscoding(tex2)) {
            rc = ktxTexture2_TranscodeBasis(tex2, KTX_TTF_RGBA32, KTX_TF_HIGH_QUALITY);
            if (rc != KTX_SUCCESS) {
                ktxTexture_Destroy(base);
                throw AppException("ktxTexture2_TranscodeBasis failed for " + io::toUtf8(ktxPath));
            }
        }
    }

    // Get mip 0, layer 0, face 0
    ktx_size_t offset = 0;
    rc = ktxTexture_GetImageOffset(base, /*level*/ 0, /*layer*/ 0, /*faceSlice*/ 0, &offset);
    if (rc != KTX_SUCCESS) {
        ktxTexture_Destroy(base);
        throw AppException("ktxTexture_GetImageOffset failed for " + io::toUtf8(ktxPath));
    }

    const uint8_t* img = static_cast<const uint8_t*>(base->pData) + offset;
    const int w = static_cast<int>(base->baseWidth);
    const int h = static_cast<int>(base->baseHeight);

    // After transcoding to RGBA32, we have 4 channels, 8 bits each
    const int comp = 4;
    const int stride = w * comp;

    fs::create_directories(pngPath.parent_path());
    int ok = writePng(pngPath, w, h, comp, img, stride);
    ktxTexture_Destroy(base);

    if (!ok) {
        throw AppException("stbi_write_png failed for " + io::toUtf8(pngPath));
    }
}

/**
 * @brief Replace all *.ktx2 references in .mtl files with *.png (converting files)
 *
 * @param mtlPath Path to the MTL file to patch
 * @throws FSException if file operations fail
 */
static void patchMtlKtx2ToPng(const fs::path& mtlPath) {
    if (!fs::exists(mtlPath))
        return;

    std::ifstream in(mtlPath);
    if (!in) {
        throw FSException("Cannot open MTL file: " + io::toUtf8(mtlPath));
    }
    std::stringstream ss;
    ss << in.rdbuf();
    std::string content = ss.str();
    in.close();

    auto endsWithKtx2 = [](const std::string& s) {
        if (s.size() < 5)
            return false;
        std::string low = s;
        str::toLower(low);
        return low.rfind(".ktx2") == low.size() - 5;
    };

    fs::path mtlDir = mtlPath.parent_path();
    std::istringstream lines(content);
    std::ostringstream out;
    std::string line;
    bool changed = false;

    const char* keys[] =
        {"map_Kd", "map_Ks", "map_Bump", "map_d", "map_Pr", "map_Pm", "map_Ps", "map_Ke", "map_Ka"};
    // A texture named twice (map_Kd and the map_d of its cutout) is converted once
    std::set<fs::path> converted;

    while (std::getline(lines, line)) {
        bool handled = false;
        for (auto* key : keys) {
            if (line.starts_with(key)) {
                size_t pos = line.find_first_of(" \t");
                std::string value = (pos == std::string::npos) ? "" : line.substr(pos + 1);
                str::trim(value);
                if (!value.empty() && endsWithKtx2(value)) {
                    fs::path ktxPath = mtlDir / io::fromUtf8(value).lexically_normal();
                    fs::path pngPath = ktxPath;
                    pngPath.replace_extension(".png");
                    try {
                        if (!converted.count(ktxPath)) {
                            convertKtx2ToPng(ktxPath, pngPath);
                            converted.insert(ktxPath);
                        }
                        std::string newLine = std::string(key) + " " + io::toUtf8(pngPath.filename());
                        out << newLine << "\n";
                        LOGD << "MTL patch: " << key << " -> " << io::toUtf8(pngPath.filename());
                        changed = true;
                        handled = true;
                    } catch (const AppException& e) {
                        LOGW << "KTX2 conversion failed, keeping original reference: " << ktxPath
                             << " (" << e.what() << ")";
                    }
                }
                break;
            }
        }
        if (!handled)
            out << line << "\n";
    }

    if (changed) {
        std::ofstream o(mtlPath, std::ios::trunc);
        if (!o) {
            throw FSException("Cannot write MTL file: " + io::toUtf8(mtlPath));
        }
        o << out.str();
        o.close();
    }
}


/**
 * @brief Rewrites the embedded texture references of an exported MTL ("*0", "*1") to the files
 * the embedded textures were extracted to. A failure is logged, not thrown.
 *
 * @param mtl The MTL file next to the exported OBJ
 * @param textureMap Embedded texture index -> extracted file name
 */
static void fixEmbeddedTextureReferences(const fs::path& mtl, const std::map<int, std::string>& textureMap) {
    if (textureMap.empty())
        return;
    try {
        std::ifstream in(mtl);
        if (in) {
            std::stringstream ss;
            ss << in.rdbuf();
            in.close();

            std::string content = ss.str();
            std::istringstream lines(content);
            std::ostringstream out;
            std::string line;
            bool changed = false;

            const char* keys[] = {"map_Kd", "map_Ks", "map_Bump", "map_d",
                                 "map_Pr", "map_Pm", "map_Ps", "map_Ke",
                                 "map_Ka", "bump", "map_bump"};

            while (std::getline(lines, line)) {
                bool handled = false;
                for (auto* key : keys) {
                    if (line.starts_with(key)) {
                        size_t pos = line.find_first_of(" \t");
                        if (pos != std::string::npos) {
                            std::string value = line.substr(pos + 1);
                            str::trim(value);

                            // Check if it's an embedded texture reference (e.g., "*0")
                            if (!value.empty() && value[0] == '*') {
                                try {
                                    int texIndex = std::stoi(value.substr(1));
                                    auto it = textureMap.find(texIndex);
                                    if (it != textureMap.end()) {
                                        std::string newLine = std::string(key) + " " + it->second;
                                        out << newLine << "\n";
                                        LOGD << "MTL fix: " << key << " " << value << " -> " << it->second;
                                        changed = true;
                                        handled = true;
                                    }
                                } catch (const std::invalid_argument &) {
                                    // Not a numeric index, keep original line.
                                } catch (const std::out_of_range &) {
                                    // Index out of int range, keep original line.
                                }
                            }
                        }
                        break;
                    }
                }
                if (!handled)
                    out << line << "\n";
            }

            if (changed) {
                std::ofstream outFile(mtl, std::ios::trunc);
                if (outFile) {
                    outFile << out.str();
                    outFile.close();
                }
            }
        }
    } catch (const std::exception& e) {
        LOGW << "Failed to fix MTL embedded texture references: " << e.what();
    }
}

/**
 * @brief Write a scene as an OBJ with its MTL
 *
 * The texture references of the MTL are made those of files: an embedded texture is extracted next to the
 * OBJ, a KTX2 image becomes a PNG.
 *
 * @param scene The Assimp scene; its materials are changed for the OBJ (vertex colours, cutouts)
 * @param objPath The OBJ to write
 * @return The path of the MTL, empty when Assimp wrote none
 * @throws AppException if the export fails
 */
static std::string exportScene(aiScene* scene, const fs::path& objPath) {
    const fs::path folder = objPath.parent_path();
    fs::create_directories(folder);
    colourMeshesWithoutVertexColours(scene);
    // After the colouring, which may copy a material: the copy is cut out as the original
    cutOutAlphaTestedTextures(scene, folder);

    std::map<int, std::string> textureMap;
    if (scene->HasTextures())
        extractEmbeddedTextures(scene, folder, textureMap);

    Assimp::Exporter exporter;
    if (exporter.Export(scene, "obj", io::toUtf8(objPath)) != AI_SUCCESS)
        throw AppException("Assimp export failed: " + std::string(exporter.GetErrorString()));

    const fs::path mtl = fs::path(objPath).replace_extension(".mtl");
    if (!fs::exists(mtl))
        return {};
    fixEmbeddedTextureReferences(mtl, textureMap);
    try {
        patchMtlKtx2ToPng(mtl);
    } catch (const AppException& e) {
        LOGW << "MTL patch failed (continuing anyway): " << e.what();
    }
    return io::toUtf8(mtl);
}

/** @brief The file name an embedded image of a glTF is extracted to */
static std::string imageFileName(const json& image, size_t index) {
    std::string type = image.value("mimeType", "");
    const std::string uri = image.value("uri", "");
    if (type.empty() && gltf::isDataUri(uri))
        type = uri.substr(5, uri.find_first_of(";,") - 5);
    const std::string kind = type.substr(type.find('/') + 1);
    const std::string extension = kind == "jpeg" ? "jpg" : kind == "ktx2" || kind == "webp" ? kind : "png";
    return "texture_" + std::to_string(index) + "." + extension;
}

/**
 * @brief Write the materials of a glTF as the MTL of an OBJ, with the embedded images next to it
 *
 * Assimp reads a glTF that has the materials and the textures of the file, and one triangle for each use of
 * a material in place of its geometry: so the geometry is never in memory, and the rules for the materials
 * (colours, cutouts, textures) are the same as for a scene that Assimp reads whole.
 */
static ExportedMaterials exportGltfMaterials(gltf::File& file, const std::vector<MaterialUse>& uses,
                                             const fs::path& objPath) {
    const fs::path folder = objPath.parent_path();
    fs::create_directories(folder);

    json document = {{"asset", {{"version", "2.0"}}}, {"scene", 0}};
    for (const char* name : {"materials", "textures", "samplers"})
        if (file.document().contains(name))
            document[name] = file.document()[name];

    // A name is one line, and no two materials have the same: the MTL would keep one of them
    std::set<std::string> names;
    if (document.contains("materials")) {
        for (auto& material : document["materials"]) {
            std::string name = material.value("name", "");
            std::replace_if(name.begin(), name.end(), [](char c) { return c == '\n' || c == '\r' || c == '\t'; }, ' ');
            str::trim(name);
            material.erase("name");
            if (name.empty())
                continue;
            const std::string base = name;
            for (unsigned n = 2; !names.insert(name).second; ++n)
                name = base + "_" + std::to_string(n);
            material["name"] = name;
        }
    }

    if (file.document().contains("images")) {
        json images = json::array();
        for (const auto& image : file.document()["images"]) {
            const std::string uri = image.value("uri", "");
            if (!image.contains("bufferView") && !gltf::isDataUri(uri)) {
                images.push_back({{"uri", uri}});
                continue;
            }
            const std::string name = imageFileName(image, images.size());
            file.extractImage(image, folder / io::fromUtf8(name));
            images.push_back({{"uri", name}});
        }
        document["images"] = images;
    }

    // Three corners of a triangle, and three white vertices for the parts with colours of their own
    const std::vector<float> values = {0, 0, 0, 1, 0, 0, 0, 1, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1};
    std::vector<unsigned char> bytes(values.size() * sizeof(float));
    std::memcpy(bytes.data(), values.data(), bytes.size());
    document["buffers"] = {{{"byteLength", bytes.size()},
                            {"uri", "data:application/octet-stream;base64," + Base64::encode(bytes)}}};
    document["bufferViews"] = {{{"buffer", 0}, {"byteLength", bytes.size()}}};
    document["accessors"] = {{{"bufferView", 0}, {"componentType", 5126}, {"count", 3}, {"type", "VEC3"},
                              {"min", {0, 0, 0}}, {"max", {1, 1, 0}}},
                             {{"bufferView", 0}, {"byteOffset", 36}, {"componentType", 5126}, {"count", 3},
                              {"type", "VEC3"}}};
    json primitives = json::array();
    for (const MaterialUse& use : uses) {
        json primitive = {{"attributes", {{"POSITION", 0}}}};
        if (use.vertexColours)
            primitive["attributes"]["COLOR_0"] = 1;
        if (use.material >= 0)
            primitive["material"] = use.material;
        primitives.push_back(primitive);
    }
    document["meshes"] = {{{"primitives", primitives}}};
    document["nodes"] = {{{"mesh", 0}}};
    document["scenes"] = {{{"nodes", {0}}}};

    const std::string text = document.dump(-1, ' ', false, json::error_handler_t::replace);
    Assimp::Importer importer;
    if (!importer.ReadFileFromMemory(text.data(), text.size(), 0, "gltf"))
        throw AppException("Cannot read the materials of the glTF: " + std::string(importer.GetErrorString()));
    const std::unique_ptr<aiScene> scene(importer.GetOrphanedScene());
    if (scene->mNumMeshes != uses.size())
        throw AppException("Cannot read the materials of the glTF");

    ExportedMaterials exported;
    // The OBJ of the triangles is written over by the geometry
    exported.mtlPath = exportScene(scene.get(), objPath);
    for (unsigned m = 0; m < scene->mNumMeshes; ++m) {
        const aiMesh* mesh = scene->mMeshes[m];
        ExportedMaterials::Use use;
        use.name = materialName(scene.get(), mesh->mMaterialIndex);
        if (!uses[m].vertexColours && mesh->mColors[0] != nullptr) {
            const aiColor4D& c = mesh->mColors[0][0];
            use.colour = {c.r, c.g, c.b};
        }
        exported.uses.push_back(use);
    }
    return exported;
}

static ConvertedModel convertGltf(gltf::File& file, const fs::path& objPath,
                                  const std::function<void(double)>& progress) {
    const auto uses = materialUses(file);
    if (uses.empty())
        throw AppException("The glTF has no triangles");
    const ExportedMaterials materials = exportGltfMaterials(file, uses, objPath);
    writeGltfAsObj(file, objPath, materials, progress);
    return {io::toUtf8(objPath), materials.mtlPath};
}

ConvertedModel convertModelToObj(const fs::path& input, const fs::path& objPath,
                                 const std::function<void(double)>& progress) {
    if (gltf::isGltfFile(input)) {
        try {
            gltf::File file(input);
            const std::string unsupported = file.unsupported();
            if (unsupported.empty())
                return convertGltf(file, objPath, progress);
            LOGD << io::toUtf8(input) << " has " << unsupported << ": Assimp reads it whole";
        } catch (const json::exception& e) {
            // A member of another type than it should be, wherever it is met
            throw AppException("Invalid glTF: " + std::string(e.what()));
        }
    }

    Assimp::Importer importer;
    // SortByPType alone only sorts primitives into per-type meshes, it does not drop them;
    // without this, a point/line mesh sitting next to a triangle mesh still reaches the
    // OBJ exporter.
    importer.SetPropertyInteger(AI_CONFIG_PP_SBP_REMOVE, aiPrimitiveType_POINT | aiPrimitiveType_LINE);
    // With normals the corners of a face without texture coordinates are "1//1"; without, the exporter writes "1/",
    // which is no OBJ
    if (!importer.ReadFile(io::toUtf8(input), aiProcess_Triangulate | aiProcess_JoinIdenticalVertices |
                                                  aiProcess_SortByPType | aiProcess_PreTransformVertices |
                                                  aiProcess_GenSmoothNormals))
        throw AppException("Assimp import failed: " + std::string(importer.GetErrorString()));
    // Owned here (Assimp is linked statically, or with the same runtime): the vertex colours
    // are changed before the export
    const std::unique_ptr<aiScene> scene(importer.GetOrphanedScene());
    return {io::toUtf8(objPath), exportScene(scene.get(), objPath)};
}

}  // namespace ddb
