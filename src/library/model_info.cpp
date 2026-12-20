/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#include "model_info.h"

#include <algorithm>
#include <cmath>
#include <fstream>

#include "exceptions.h"
#include "gltf.h"
#include "logger.h"
#include "mio.h"
#include "plyconv.h"
#include "stl.h"
#include "text_writer.h"

namespace ddb
{
    void ModelInfoCollector::vertex(double x, double y, double z)
    {
        if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z))
            return;
        if (!info_.hasBounds)
        {
            info_.hasBounds = true;
            info_.minX = info_.maxX = x;
            info_.minY = info_.maxY = y;
            info_.minZ = info_.maxZ = z;
            return;
        }
        info_.minX = std::min(info_.minX, x);
        info_.maxX = std::max(info_.maxX, x);
        info_.minY = std::min(info_.minY, y);
        info_.maxY = std::max(info_.maxY, y);
        info_.minZ = std::min(info_.minZ, z);
        info_.maxZ = std::max(info_.maxZ, z);
    }

    void ObjInfoReader::line(const std::string &line)
    {
        const auto isSpace = [](char c) { return c == ' ' || c == '\t' || c == '\r'; };
        const char *p = line.c_str();
        while (isSpace(*p))
            p++;

        if (!continued_)
        {
            if (*p == 'v' && isSpace(p[1]))
            {
                double v[3];
                const char *at = p + 1, *end = line.c_str() + line.size();
                if (!readNumber(at, end, v[0]) || !readNumber(at, end, v[1]) || !readNumber(at, end, v[2]))
                    return;
                collector_.vertex(v[0], v[1], v[2]);
                return;
            }
            if (*p != 'f' || !isSpace(p[1]))
                return;
            p++;
            corners_ = 0;
        }

        continued_ = false;
        while (true)
        {
            while (isSpace(*p))
                p++;
            if (*p == '\0' || *p == '#')
                break;
            if (*p == '\\')
            {
                continued_ = true;
                return;
            }
            corners_++;
            while (*p != '\0' && *p != '\\' && !isSpace(*p))
                p++;
        }
        if (corners_ >= 3)
            collector_.triangles(corners_ - 2);
    }

    namespace
    {
        ModelInfo readObjInfo(const fs::path &obj)
        {
            std::ifstream in(obj, std::ios::binary);
            if (!in.is_open())
                throw FSException("Cannot open " + io::toUtf8(obj));
            ObjInfoReader reader;
            std::string line;
            while (std::getline(in, line))
                reader.line(line);
            return reader.info();
        }

        ModelInfo readInfo(const fs::path &model)
        {
            if (gltf::isGltfFile(model))
                return gltf::readModelInfo(model).value_or(ModelInfo());
            const io::Path path(model);
            if (path.checkExtension({"ply"}))
                return readPlyModelInfo(model);
            if (path.checkExtension({"stl"}))
                return readStlModelInfo(model);
            return readObjInfo(model);
        }
    } // namespace

    bool getModelInfo(const std::string &inputModel, ModelInfo &info)
    {
        // The caller does without (a model with no footprint): indexing must not fail on a malformed model
        try
        {
            const ModelInfo read = readInfo(io::fromUtf8(inputModel));
            if (!read.hasBounds || read.faceCount == 0)
                return false;
            info = read;
            return true;
        }
        catch (const std::exception &e)
        {
            LOGD << "getModelInfo failed for " << inputModel << ": " << e.what();
            return false;
        }
    }
} // namespace ddb
