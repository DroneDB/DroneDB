/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef MODEL_INFO_H
#define MODEL_INFO_H

#include <cstdint>
#include <limits>
#include <string>

#include "3d.h"

namespace ddb
{
    // Collects the bounds and the triangles of a model as its file is read
    class ModelInfoCollector
    {
      public:
        void vertex(double x, double y, double z);
        void triangles(uint64_t count) { info_.faceCount += count; }
        // hasBounds is false without a vertex
        const ModelInfo &info() const { return info_; }

      private:
        ModelInfo info_;
    };

    // Reads the lines of an OBJ for its info: the `v` lines for the bounds (every vertex, also one that no face
    // uses), the `f` lines for the triangles their polygons make
    class ObjInfoReader
    {
      public:
        void line(const std::string &line);
        const ModelInfo &info() const { return collector_.info(); }

      private:
        ModelInfoCollector collector_;
        // The corners of a face whose line ends with a backslash and goes on in the next one
        uint64_t corners_ = 0;
        bool continued_ = false;
    };
} // namespace ddb

#endif // MODEL_INFO_H
