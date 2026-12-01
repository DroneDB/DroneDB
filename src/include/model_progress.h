/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef MODEL_PROGRESS_H
#define MODEL_PROGRESS_H

namespace ddb
{
    // How a model build reports its progress (DDBBuildEx2): the phase "model", the first part
    // of the fraction for the bm3d file and the rest for the 3D Tiles
    namespace model_progress
    {
        // The phase of every report of a model build between its start and the publishing
        inline constexpr const char *Phase = "model";

        // The part of the fraction that bm3d fills (0 to this); Obj2Tiles fills the rest
        inline constexpr double Bm3dShare = 0.3;
    } // namespace model_progress
} // namespace ddb

#endif // MODEL_PROGRESS_H
