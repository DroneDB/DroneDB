/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// A model or a splat takes its georeference from a sidecar near it (an ODM coords.txt, a reference_lla.json,
// a georef.json: detectLocalFrameGeoref). The files of a folder are added in any order (an upload sends
// several at a time), so an add, a removal or a move of such a sidecar parses again the entries it may
// georeference, by the same rule as the search, and only those.

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "dbops.h"
#include "entry_handler.h"
#include "gtest/gtest.h"
#include "json.h"
#include "local_frame_georef.h"
#include "test.h"
#include "testarea.h"
#include "utils.h"

namespace
{
    using namespace ddb;

    const std::string kObj = "v 0 0 0\nv 10 0 0\nv 10 10 0\nf 1 2 3\n";
    // WGS84 UTM 15N, the offset of the local frame
    const std::string kCoords = "WGS84 UTM 15N\n500000 4500000\n";

    struct Dataset : IndexFixture
    {
        explicit Dataset(const std::string &name) : IndexFixture(name) {}

        fs::path path(const std::string &rel) const { return root / fs::path(rel); }

        void write(const std::string &rel, const std::string &content) const
        {
            fs::create_directories(path(rel).parent_path());
            std::ofstream(path(rel), std::ios::binary) << content;
        }

        void add(const std::string &rel) { addToIndex(db.get(), {path(rel).string()}); }
        void remove(const std::string &rel) { removeFromIndex(db.get(), {path(rel).string()}); }

        json properties(const std::string &rel) const
        {
            const auto e = getEntry(db.get(), rel);
            EXPECT_TRUE(e.has_value()) << rel;
            return e ? e->properties : json::object();
        }

        bool georeferenced(const std::string &rel) const
        {
            return properties(rel).value("georeferenced", false);
        }

        std::string crsOf(const std::string &rel) const
        {
            const json p = properties(rel);
            return p.contains("georef") ? p["georef"].value("crs", std::string()) : std::string();
        }
    };

    const std::string kModel = "project/odm_texturing/odm_textured_model_geo.obj";
    const std::string kCoordsPath = "project/odm_georeferencing/coords.txt";

    // The rule of the search, read backwards
    TEST(GeorefSidecar, theDependantsOfASidecarAreTheFilesTheSearchFindsItFor)
    {
        const auto odm = localFrameGeorefDependants("project/odm_georeferencing/coords.txt");
        ASSERT_EQ(odm.size(), 3u);
        // The coords.txt beside them, the project folder, and the folders right below it
        EXPECT_TRUE(odm[0].contains("project/odm_georeferencing/model.obj"));
        EXPECT_TRUE(odm[1].contains("project/model.obj"));
        EXPECT_TRUE(odm[2].contains("project/odm_texturing/odm_textured_model_geo.obj"));
        for (const auto &d : odm)
        {
            EXPECT_FALSE(d.contains("project/odm_texturing/deeper/model.obj"));
            EXPECT_FALSE(d.contains("other/odm_texturing/model.obj"));
            EXPECT_FALSE(d.contains("projectX/odm_texturing/model.obj"));
        }

        const auto root = localFrameGeorefDependants("odm_georeferencing/coords.txt");
        ASSERT_EQ(root.size(), 3u);
        EXPECT_TRUE(root[2].contains("odm_texturing/model.obj"));
        EXPECT_TRUE(root[1].contains("model.obj"));

        const auto own = localFrameGeorefDependants("scans/statue.geo.json");
        ASSERT_EQ(own.size(), 1u);
        EXPECT_TRUE(own[0].contains("scans/statue.obj"));
        EXPECT_FALSE(own[0].contains("scans/other.obj"));

        const auto lla = localFrameGeorefDependants("project/opensfm/reference_lla.json");
        EXPECT_TRUE(std::any_of(lla.begin(), lla.end(),
                                [](const GeorefDependants &d) { return d.contains("project/odm_texturing/m.obj"); }));

        EXPECT_TRUE(localFrameGeorefDependants("project/readme.txt").empty());
        EXPECT_TRUE(localFrameGeorefDependants("project/odm_georeferencing/coords.txt.bak").empty());
        EXPECT_TRUE(localFrameGeorefDependants("project/mycoords.txt").empty());
    }

    // A splat trained in the frame of an ODM project takes the georeference of the project as a model does
    TEST(GeorefSidecar, aSplatIndexedBeforeItsCoordsTxtIsGeoreferencedWhenItArrives)
    {
        Dataset ds(TEST_NAME);
        const std::string splat = "project/splats/scene.splat";
        ds.write(splat, std::string(32, '\0'));
        ds.add(splat);
        ASSERT_EQ(getEntry(ds.db.get(), splat)->type, EntryType::GaussianSplat);
        ASSERT_FALSE(ds.georeferenced(splat));

        ds.write(kCoordsPath, kCoords);
        ds.add(kCoordsPath);
        EXPECT_TRUE(ds.georeferenced(splat));
        EXPECT_EQ(ds.crsOf(splat), "EPSG:32615");

        ds.remove(kCoordsPath);
        EXPECT_FALSE(ds.georeferenced(splat));
    }

    // The model of an ODM project copied before its odm_georeferencing/: it was left in local space until a
    // rescan of the entry
    TEST(GeorefSidecar, aModelIndexedBeforeItsCoordsTxtIsGeoreferencedWhenItArrivesAndNotOnceItGoes)
    {
        Dataset ds(TEST_NAME);
        ds.write(kModel, kObj);
        ds.write("elsewhere/odm_texturing/model.obj", kObj);
        ds.add(kModel);
        ds.add("elsewhere/odm_texturing/model.obj");
        ASSERT_FALSE(ds.georeferenced(kModel));

        ds.write(kCoordsPath, kCoords);
        ds.add(kCoordsPath);
        EXPECT_TRUE(ds.georeferenced(kModel));
        EXPECT_EQ(ds.crsOf(kModel), "EPSG:32615");
        EXPECT_FALSE(ds.georeferenced("elsewhere/odm_texturing/model.obj")) << "a model of another project";

        // Removed from the index while the file is still on disk (hosts delete it afterwards)
        ds.remove(kCoordsPath);
        EXPECT_FALSE(ds.georeferenced(kModel));
    }

    // A changed sidecar changes the georeference; a folder removed with the sidecar in it takes it away
    TEST(GeorefSidecar, aReplacedSidecarAndARemovedFolderOfItRefreshTheModel)
    {
        Dataset ds(TEST_NAME);
        ds.write(kModel, kObj);
        ds.write(kCoordsPath, kCoords);
        ds.add(kModel);
        ds.add(kCoordsPath);
        ASSERT_EQ(ds.crsOf(kModel), "EPSG:32615");

        ds.write(kCoordsPath, "WGS84 UTM 16N\n500000 4500000\n");
        ds.add(kCoordsPath);
        EXPECT_EQ(ds.crsOf(kModel), "EPSG:32616");

        ds.remove("project/odm_georeferencing");
        EXPECT_FALSE(ds.georeferenced(kModel));
    }

    // The sidecar of the folder of the model, and the moves of the sidecar and of the model
    TEST(GeorefSidecar, aMoveOfTheSidecarOrOfTheModelRefreshesTheModel)
    {
        Dataset ds(TEST_NAME);
        ds.write("scans/statue.obj", kObj);
        ds.add("scans/statue.obj");
        ASSERT_FALSE(ds.georeferenced("scans/statue.obj"));

        ds.write("scans/georef.json", R"({"latitude": 45.0, "longitude": 9.0})");
        ds.add("scans/georef.json");
        EXPECT_TRUE(ds.georeferenced("scans/statue.obj"));

        // The sidecar moved away (as a host moves it: the file first)
        fs::create_directories(ds.path("notes"));
        fs::rename(ds.path("scans/georef.json"), ds.path("notes/georef.json"));
        moveEntry(ds.db.get(), "scans/georef.json", "notes/georef.json");
        EXPECT_FALSE(ds.georeferenced("scans/statue.obj"));

        // The model moved next to it
        fs::rename(ds.path("scans/statue.obj"), ds.path("notes/statue.obj"));
        moveEntry(ds.db.get(), "scans/statue.obj", "notes/statue.obj");
        EXPECT_TRUE(ds.georeferenced("notes/statue.obj"));
    }

    // The folder of the textured model of an ODM project moved out of the project, and back
    TEST(GeorefSidecar, aModelFolderMovedOutOfItsProjectLosesTheGeoreferenceOfTheProject)
    {
        Dataset ds(TEST_NAME);
        ds.write(kModel, kObj);
        ds.write(kCoordsPath, kCoords);
        ds.add("project");
        ASSERT_TRUE(ds.georeferenced(kModel));

        fs::rename(ds.path("project/odm_texturing"), ds.path("odm_texturing"));
        moveEntry(ds.db.get(), "project/odm_texturing", "odm_texturing");
        EXPECT_FALSE(ds.georeferenced("odm_texturing/odm_textured_model_geo.obj"));

        fs::rename(ds.path("odm_texturing"), ds.path("project/odm_texturing"));
        moveEntry(ds.db.get(), "odm_texturing", "project/odm_texturing");
        EXPECT_TRUE(ds.georeferenced(kModel));
    }

} // namespace
