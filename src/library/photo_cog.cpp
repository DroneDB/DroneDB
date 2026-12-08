/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#include "photo_cog.h"

#include <mutex>
#include <string>
#include <unordered_map>

#include "cancellation.h"
#include "cog.h"
#include "fileversion.h"
#include "mio.h"
#include "raster_artefacts.h"
#include "threadlock.h"
#include "tilers_call.h"

namespace ddb
{
    namespace
    {
        // The COGs of photos that someone holds, by photo and version. Only weak references: a COG goes with its
        // last holder, not with this map, which forgets it at the next insert.
        struct SharedCogs
        {
            std::mutex mutex;
            std::unordered_map<std::string, std::weak_ptr<const PhotoCog>> cogs;
        };

        SharedCogs &sharedCogs()
        {
            // Never destroyed: a tiler kept by the tiler cache (which is never destroyed either) may let its COG go
            // after the static objects are gone
            static auto *shared = new SharedCogs();
            return *shared;
        }

        std::shared_ptr<const PhotoCog> heldCog(const std::string &key)
        {
            SharedCogs &shared = sharedCogs();
            const std::lock_guard<std::mutex> lock(shared.mutex);
            const auto it = shared.cogs.find(key);
            return it == shared.cogs.end() ? nullptr : it->second.lock();
        }

        void share(const std::string &key, const std::shared_ptr<const PhotoCog> &cog)
        {
            SharedCogs &shared = sharedCogs();
            const std::lock_guard<std::mutex> lock(shared.mutex);
            std::erase_if(shared.cogs, [](const auto &entry) { return entry.second.expired(); });
            shared.cogs[key] = cog;
        }
    } // namespace

    std::shared_ptr<const PhotoCog> PhotoCog::of(const fs::path &photo, const raster::PhotoGeoreference &georeference)
    {
        const std::string key = cacheKeyPath(photo) + "|" + fileVersion(photo);
        if (auto cog = heldCog(key))
            return cog;

        // One build per photo at a time: the callers that come while it runs wait for it and take what it made
        const ThreadLock building("photo-cog|" + key);
        if (auto cog = heldCog(key))
            return cog;

        cancel::throwIfCanceled();
        std::shared_ptr<const PhotoCog> cog(new PhotoCog(photo, georeference));
        share(key, cog);
        return cog;
    }

    PhotoCog::PhotoCog(const fs::path &photo, const raster::PhotoGeoreference &georeference)
        : request_(std::make_unique<raster::RequestFolder>("photo-cog-")), cog_(request_->path() / "cog.tif")
    {
        // Warped from the corners of the footprint of the photo, as the tiles of the photo are placed. A build that
        // throws takes the folder with it.
        buildCogInPrivateFolder(io::toUtf8(photo), cog_, {}, georeference);
    }

    PhotoCog::~PhotoCog()
    {
        // ddb-tilers keeps the files it tiles open between tiles, and the tilers that read this COG own no part of
        // its folder: it is closed before the folder goes, so that Windows can remove it and the disk space is
        // given back
        ddbtReleaseSources();
    }

} // namespace ddb
