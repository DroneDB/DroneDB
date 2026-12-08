/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef PHOTO_COG_H
#define PHOTO_COG_H

#include <memory>

#include "fs.h"
#include "raster_protocol.h"

namespace ddb
{
    namespace raster
    {
        class RequestFolder;
    }

    /// The COG of a photo (the one buildCogInPrivateFolder makes of it with its footprint), which the tiles of the
    /// photo asked with visualization parameters are drawn from. It is in a request folder of its own, and one
    /// exists per photo at a time however many tilers of the photo the process holds: the tiler cache hands each
    /// request a tiler of its own, so a map that asks a dozen tiles of a photo at once would otherwise build the
    /// same COG a dozen times, each with threads of the build pool, and keep as many copies on disk. The COG and
    /// its folder go when the last holder lets it go; nothing of it is kept in the artefact cache. Once made it is
    /// only read, so any thread may read it.
    class PhotoCog
    {
    public:
        /// The COG of `photo` as the file is now (its place, cacheKeyPath, and its version, fileVersion): the one
        /// another holder keeps, else one made now. The callers for the same photo wait for a single build and then
        /// share it; a changed photo gets a COG of its own and the earlier one goes with its last holder. A build
        /// that fails leaves nothing behind, and the next call builds again.
        /// @throws CanceledException when the call is canceled before its build; what buildCogInPrivateFolder throws
        static std::shared_ptr<const PhotoCog> of(const fs::path &photo, const raster::PhotoGeoreference &georeference);

        ~PhotoCog();
        PhotoCog(const PhotoCog &) = delete;
        PhotoCog &operator=(const PhotoCog &) = delete;

        /// The COG (an artefact while this lives)
        const fs::path &path() const noexcept { return cog_; }

    private:
        PhotoCog(const fs::path &photo, const raster::PhotoGeoreference &georeference);

        std::unique_ptr<raster::RequestFolder> request_;
        fs::path cog_;
    };

} // namespace ddb

#endif // PHOTO_COG_H
