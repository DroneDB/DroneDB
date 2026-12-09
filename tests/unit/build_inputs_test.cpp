/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// A build publishes only an output made from the files that are there when it publishes. The files of a
// folder arrive one upload at a time: the .dbf of a shapefile may arrive while the .shp builds, and the build
// of the .dbf then finds the build lock held and leaves the work to the build that holds it. That build checks,
// right before it publishes and under the lock, that the files it read (the main file and the sidecars of the
// SidecarRules) are as it found them, and builds again from the files as they are when they are not. The moment
// is opened with the test seam of the build (setBeforePublishHookForTesting), so the interleaving is
// deterministic.

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <string>
#include <vector>

#include "build.h"
#include "build_internal.h"
#include "dbops.h"
#include "entry_handler.h"
#include "exceptions.h"
#include "gdal_inc.h"
#include "gtest/gtest.h"
#include "ogr_api.h"
#include "ogr_srs_api.h"
#include "test.h"
#include "testarea.h"
#include "utils.h"

namespace
{
    using namespace ddb;

    struct Dataset : IndexFixture
    {
        explicit Dataset(const std::string &name) : IndexFixture(name) {}
        ~Dataset() { setBeforePublishHookForTesting(nullptr); }

        fs::path path(const std::string &rel) const { return root / fs::path(rel); }

        void add(const std::vector<std::string> &rels) const
        {
            std::vector<std::string> abs;
            for (const auto &r : rels)
                abs.push_back(path(r).string());
            addToIndex(db.get(), abs);
        }

        fs::path gpkgOf(const std::string &rel) const
        {
            const auto e = getEntry(db.get(), rel);
            EXPECT_TRUE(e.has_value()) << rel;
            return db->buildDirectory() / (e ? entryHandler(e->type).buildKey(*e) : std::string()) / "vec" /
                   "source.gpkg";
        }
    };

    // The number of fields of the first layer of a GeoPackage, -1 when it cannot be read
    int fieldsOf(const fs::path &gpkg)
    {
        GDALDatasetH ds = GDALOpenEx(gpkg.string().c_str(), GDAL_OF_VECTOR | GDAL_OF_READONLY, nullptr, nullptr,
                                     nullptr);
        if (ds == nullptr)
            return -1;
        OGRLayerH layer = GDALDatasetGetLayer(ds, 0);
        const int fields = layer != nullptr ? OGR_FD_GetFieldCount(OGR_L_GetLayerDefn(layer)) : -1;
        GDALClose(ds);
        return fields;
    }

    // roads.shp, .shx, .dbf (a "name" field) and .prj: three points in EPSG:4326
    void writeShapefile(const fs::path &shp)
    {
        GDALDriverH drv = GDALGetDriverByName("ESRI Shapefile");
        ASSERT_NE(drv, nullptr);
        GDALDatasetH ds = GDALCreate(drv, shp.string().c_str(), 0, 0, 0, GDT_Unknown, nullptr);
        ASSERT_NE(ds, nullptr);
        OGRSpatialReferenceH srs = OSRNewSpatialReference(nullptr);
        OSRImportFromEPSG(srs, 4326);
        OGRLayerH layer = GDALDatasetCreateLayer(ds, shp.stem().string().c_str(), srs, wkbPoint, nullptr);
        ASSERT_NE(layer, nullptr);
        OGRFieldDefnH fld = OGR_Fld_Create("name", OFTString);
        OGR_L_CreateField(layer, fld, TRUE);
        OGR_Fld_Destroy(fld);
        for (int i = 0; i < 3; i++)
        {
            OGRFeatureH feat = OGR_F_Create(OGR_L_GetLayerDefn(layer));
            OGR_F_SetFieldString(feat, 0, ("p" + std::to_string(i)).c_str());
            OGRGeometryH pt = OGR_G_CreateGeometry(wkbPoint);
            OGR_G_SetPoint_2D(pt, 0, 9.18 + i * 0.001, 45.46);
            OGR_F_SetGeometry(feat, pt);
            OGR_G_DestroyGeometry(pt);
            ASSERT_EQ(OGR_L_CreateFeature(layer, feat), OGRERR_NONE);
            OGR_F_Destroy(feat);
        }
        OSRDestroySpatialReference(srs);
        GDALClose(ds);
    }

    // A shapefile indexed without its .dbf, which waits in `stash`
    void shapefileWithoutDbf(Dataset &ds, const fs::path &stash)
    {
        writeShapefile(ds.path("roads.shp"));
        fs::create_directories(stash);
        fs::rename(ds.path("roads.dbf"), stash / "roads.dbf");
        fs::remove(ds.path("roads.cpg"));
        ds.add({"roads.shp", "roads.shx", "roads.prj"});
    }

    // The files a build compares are those of the sidecar table, in the spellings GDAL looks for
    TEST(BuildInputs, theSidecarsABuildComparesAreThoseOfTheSidecarTable)
    {
        const auto files = sidecarFilesOf("a/roads.shp");
        for (const char *name : {"a/roads.dbf", "a/roads.DBF", "a/roads.Dbf", "a/roads.shx", "a/roads.prj",
                                 "a/roads.cpg"})
            EXPECT_NE(std::find(files.begin(), files.end(), fs::path(name)), files.end()) << name;
        EXPECT_EQ(files.size(), 12u);
        EXPECT_EQ(sidecarFilesOf("a/plan.dxf").size(), 3u) << "its .prj";
        EXPECT_EQ(sidecarFilesOf("a/parcels.gml").size(), 6u) << "its .xsd and .gfs";
        // A model or a splat takes its georeference from its entry, which names its build
        EXPECT_TRUE(sidecarFilesOf("a/model.obj").empty());
        EXPECT_TRUE(sidecarFilesOf("a/scene.ply").empty());
        EXPECT_TRUE(sidecarFilesOf("a/ortho.tif").empty());
    }

    // The .dbf arrives (on disk and indexed) while the .shp builds, before the build publishes: its own build finds
    // the lock held, and the build of the .shp publishes one output, with the attributes. Before, it published
    // the output it had made without them, which stayed complete.
    TEST(BuildInputs, aDbfThatArrivesWhileTheShapefileBuildsIsInTheOneOutputItPublishes)
    {
        Dataset ds(TEST_NAME);
        const fs::path stash = ds.ta.getPath("stash");
        shapefileWithoutDbf(ds, stash);

        std::vector<int> checks;
        bool publishedBeforeTheSecondCheck = false;
        setBeforePublishHookForTesting([&](int build) {
            checks.push_back(build);
            if (build == 1)
            {
                fs::rename(stash / "roads.dbf", ds.path("roads.dbf"));
                ds.add({"roads.dbf"});
                // What the upload of the .dbf asks for: the lock holder does the work
                EXPECT_THROW(ddb::build(ds.db.get(), "roads.dbf", ""), BuildInProgressException);
            }
            else
                publishedBeforeTheSecondCheck = fs::exists(ds.gpkgOf("roads.shp"));
        });
        ddb::build(ds.db.get(), "roads.shp", "");
        setBeforePublishHookForTesting(nullptr);

        EXPECT_EQ(checks, (std::vector<int>{1, 2}));
        EXPECT_FALSE(publishedBeforeTheSecondCheck) << "the output without attributes was published";
        EXPECT_TRUE(isBuildComplete(ds.db.get(), "roads.shp"));
        EXPECT_EQ(fieldsOf(ds.gpkgOf("roads.shp")), 1) << "the attributes of the .dbf";
    }

    // A build whose files do not change checks once and publishes once
    TEST(BuildInputs, aBuildWhoseFilesStayAsTheyArePublishesOnce)
    {
        Dataset ds(TEST_NAME);
        writeShapefile(ds.path("roads.shp"));
        ds.add({"roads.shp", "roads.shx", "roads.dbf", "roads.prj"});

        std::vector<int> checks;
        setBeforePublishHookForTesting([&](int build) { checks.push_back(build); });
        ddb::build(ds.db.get(), "roads.shp", "");
        setBeforePublishHookForTesting(nullptr);

        EXPECT_EQ(checks, (std::vector<int>{1}));
        EXPECT_EQ(fieldsOf(ds.gpkgOf("roads.shp")), 1);
    }

    // A sidecar removed while the .shp builds: the output made with it is not published
    TEST(BuildInputs, aDbfRemovedWhileTheShapefileBuildsIsNotInTheOutput)
    {
        Dataset ds(TEST_NAME);
        writeShapefile(ds.path("roads.shp"));
        ds.add({"roads.shp", "roads.shx", "roads.dbf", "roads.prj"});

        setBeforePublishHookForTesting([&](int build) {
            if (build == 1)
                fs::remove(ds.path("roads.dbf"));
        });
        ddb::build(ds.db.get(), "roads.shp", "");
        setBeforePublishHookForTesting(nullptr);

        EXPECT_EQ(fieldsOf(ds.gpkgOf("roads.shp")), 0);
    }

    // Files that change at every build: the build stops after MaxBuildsOnChangingInputs builds with an error
    // that says so, and publishes nothing
    TEST(BuildInputs, aSidecarThatKeepsChangingFailsTheBuildWithNothingPublished)
    {
        Dataset ds(TEST_NAME);
        writeShapefile(ds.path("roads.shp"));
        ds.add({"roads.shp", "roads.shx", "roads.dbf", "roads.prj"});

        std::vector<int> checks;
        setBeforePublishHookForTesting([&](int build) {
            checks.push_back(build);
            writeFile(ds.path("roads.cpg"), "UTF-" + std::to_string(build));
        });
        try
        {
            ddb::build(ds.db.get(), "roads.shp", "");
            ADD_FAILURE() << "the build published an output of files that changed";
        }
        catch (const AppException &e)
        {
            EXPECT_NE(std::string(e.what()).find("changed during each of 3 builds"), std::string::npos) << e.what();
        }
        setBeforePublishHookForTesting(nullptr);

        EXPECT_EQ(checks, (std::vector<int>{1, 2, 3}));
        EXPECT_FALSE(fs::exists(ds.gpkgOf("roads.shp")));
        EXPECT_FALSE(isBuildComplete(ds.db.get(), "roads.shp"));
    }

    // The main file changed while it built: its content is another entry, with a build of its own; nothing of
    // this one is published and it is not made again from the new content
    TEST(BuildInputs, aMainFileThatChangesWhileItBuildsPublishesNothing)
    {
        Dataset ds(TEST_NAME);
        writeShapefile(ds.path("roads.shp"));
        ds.add({"roads.shp", "roads.shx", "roads.dbf", "roads.prj"});

        std::vector<int> checks;
        setBeforePublishHookForTesting([&](int build) {
            checks.push_back(build);
            fs::last_write_time(ds.path("roads.shp"), fs::last_write_time(ds.path("roads.shp")) + std::chrono::seconds(5));
        });
        EXPECT_THROW(ddb::build(ds.db.get(), "roads.shp", ""), AppException);
        setBeforePublishHookForTesting(nullptr);

        EXPECT_EQ(checks, (std::vector<int>{1}));
        EXPECT_FALSE(fs::exists(ds.gpkgOf("roads.shp")));
    }

} // namespace
