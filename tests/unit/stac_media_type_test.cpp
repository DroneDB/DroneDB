/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

#include "gtest/gtest.h"
#include "entry_handler.h"
#include "stac.h"

namespace
{

    using namespace ddb;

    struct Row
    {
        const char *path, *type;
    };

    // The declared types are those of the files of a build folder only: the entries of a user, whatever
    // their folder is called, have the type of their extension
    TEST(stacMediaType, aFileOfAUserHasTheTypeOfItsExtension)
    {
        const Row rows[] = {
            {"ortho.tif", "image/tiff"},
            {"ortho.COG", "image/tiff"}, // a GeoTIFF of a user named .cog is a TIFF as a .tif is
            {"cog/cog.tif", "image/tiff"},
            {"ortho/cog/cog.tif", "image/tiff"},
            {"ortho.jp2", "image/jp2"},
            {"DJI_0018.JPG", "image/jpeg"},
            {"cloud.las", "application/vnd.las"},
            {"Tile.LAZ", "application/vnd.laszip"}, // a plain .laz is not COPC
            {"copc/cloud.copc.laz", "application/vnd.laszip"},
            {"scene.bm3d", "application/vnd.dronedb.bm3d"},
            {"survey.gpkg", "application/geopackage+sqlite3"},
            {"area.geojson", "application/geo+json"},
            {"notes.md", "text/markdown"},
            {"unknown.zzz", "application/octet-stream"},
        };
        for (const auto &row : rows)
            EXPECT_EQ(stacMediaType(row.path), row.type) << row.path;
    }

    // FR-DEV-15: the media type of a build artifact comes from the declaration of its entry handler, at
    // the end of any path and in any case; another file of a build folder has the type of its extension
    TEST(stacMediaType, aBuildFileHasTheTypeOfItsArtifact)
    {
        const char *const copc = "application/vnd.laszip+copc";
        const char *const cog = "image/tiff; application=geotiff; profile=cloud-optimized";
        const Row rows[] = {
            {"copc/cloud.copc.laz", copc},
            {"5d41402abc4b/COPC/Cloud.COPC.laz", copc},
            {"ortho/cog/cog.tif", cog},
            {"vec/source.gpkg", "application/geopackage+sqlite3"},
            {"model/model.bm3d", "application/vnd.dronedb.bm3d"},
            {"cloud.copc.laz", "application/vnd.laszip"}, // the name of the artifact, not its place
            {"tile.laz", "application/vnd.laszip"},
        };
        for (const auto &row : rows)
            EXPECT_EQ(stacArtifactMediaType(row.path), row.type) << row.path;
    }

    // Every file artifact that a handler declares has its declared type as a STAC media type
    TEST(stacMediaType, everyDeclaredFileArtifactResolvesToItsType)
    {
        int checked = 0;
        for (const EntryHandler *handler : entryHandlers())
            for (const auto &a : handler->artifacts())
            {
                if (a.kind != ArtifactKind::File) continue;
                EXPECT_EQ(stacArtifactMediaType(a.path), a.mediaType) << a.role << " " << a.path;
                checked++;
            }
        EXPECT_GE(checked, 8);
    }

} // namespace
