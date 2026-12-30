/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// A vector file reads files beside it with its stem (the .shx, .dbf, .prj and .cpg of a shapefile, the .xsd
// of a GML: the SidecarRules of the entry handlers). The files of a folder arrive in any order (an upload sends
// them one by one, or several at a time), so an add, a change or a removal of such a sidecar parses its main
// file again, drops what is built of it, and an add reports it in "changed".

#include <algorithm>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

#include "build.h"
#include "build_manifest.h"
#include "dbops.h"
#include "ddb.h"
#include "entry_handler.h"
#include "gdal_inc.h"
#include "gtest/gtest.h"
#include "hash.h"
#include "json.h"
#include "ogr_api.h"
#include "ogr_srs_api.h"
#include "test.h"
#include "testarea.h"
#include "utils.h"
#include "vector.h"

namespace
{
    using namespace ddb;

    struct Dataset : IndexFixture
    {
        explicit Dataset(const std::string &name) : IndexFixture(name) {}

        fs::path path(const std::string &rel) const { return root / fs::path(rel); }

        // Adds the files at `rels` as a host does (DDBAddWithOptions) and returns the result
        json addWithOptions(const std::vector<std::string> &rels) const
        {
            std::vector<std::string> files;
            for (const auto &rel : rels)
                files.push_back(path(rel).string());
            std::vector<const char *> paths;
            for (const auto &f : files)
                paths.push_back(f.c_str());
            DDBAddOptions options{false, true, 2};
            char *output = nullptr;
            EXPECT_EQ(DDBAddWithOptions(root.string().c_str(), paths.data(), static_cast<int>(paths.size()),
                                        &options, &output),
                      DDBERR_NONE)
                << DDBGetLastError();
            if (output == nullptr)
                return json::object();
            json result = json::parse(output);
            DDBFree(output);
            return result;
        }

        json properties(const std::string &rel) const
        {
            const auto e = getEntry(db.get(), rel);
            EXPECT_TRUE(e.has_value()) << rel;
            return e ? e->properties : json::object();
        }

        fs::path gpkgOf(const std::string &rel) const
        {
            const auto e = getEntry(db.get(), rel);
            EXPECT_TRUE(e.has_value()) << rel;
            return db->buildDirectory() / (e ? entryHandler(e->type).buildKey(*e) : std::string()) / "vec" /
                   "source.gpkg";
        }
    };

    // The fields and the extent of the first layer of a GeoPackage
    struct Layer
    {
        bool opened = false;
        int fields = 0;
        OGREnvelope extent;
    };

    Layer readLayer(const fs::path &gpkg)
    {
        Layer l;
        GDALDatasetH ds = GDALOpenEx(gpkg.string().c_str(), GDAL_OF_VECTOR | GDAL_OF_READONLY, nullptr, nullptr,
                                     nullptr);
        if (ds == nullptr)
            return l;
        OGRLayerH layer = GDALDatasetGetLayer(ds, 0);
        if (layer != nullptr)
        {
            l.opened = true;
            l.fields = OGR_FD_GetFieldCount(OGR_L_GetLayerDefn(layer));
            OGR_L_GetExtent(layer, &l.extent, TRUE);
        }
        GDALClose(ds);
        return l;
    }

    // Three points in Milan, in WGS84 UTM 32N, with a "name" field: roads.shp, .shx, .dbf, .prj (and what else
    // the driver writes)
    void writeUtmShapefile(const fs::path &shp)
    {
        fs::create_directories(shp.parent_path());
        GDALDriverH drv = GDALGetDriverByName("ESRI Shapefile");
        ASSERT_NE(drv, nullptr);
        GDALDatasetH ds = GDALCreate(drv, shp.string().c_str(), 0, 0, 0, GDT_Unknown, nullptr);
        ASSERT_NE(ds, nullptr);
        OGRSpatialReferenceH srs = OSRNewSpatialReference(nullptr);
        OSRImportFromEPSG(srs, 32632);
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
            OGR_G_SetPoint_2D(pt, 0, 514000.0 + i * 100.0, 5034000.0 + i * 100.0);
            OGR_F_SetGeometry(feat, pt);
            OGR_G_DestroyGeometry(pt);
            ASSERT_EQ(OGR_L_CreateFeature(layer, feat), OGRERR_NONE);
            OGR_F_Destroy(feat);
        }
        OSRDestroySpatialReference(srs);
        GDALClose(ds);
    }

    // Moves the files of the stem of `main` but `main` itself to `stash`; returns their names
    std::vector<std::string> stashSidecars(const fs::path &main, const fs::path &stash)
    {
        fs::create_directories(stash);
        std::vector<std::string> names;
        for (const auto &f : fs::directory_iterator(main.parent_path()))
            if (f.path().stem() == main.stem() && f.path() != main)
            {
                names.push_back(f.path().filename().string());
                fs::rename(f.path(), stash / f.path().filename());
            }
        std::sort(names.begin(), names.end());
        return names;
    }

    // The entry of `path` in the "changed" array of an add result, or null
    json changedEntry(const json &result, const std::string &path)
    {
        for (const auto &e : result.value("changed", json::array()))
            if (e.value("path", "") == path)
                return e;
        return nullptr;
    }

    const json &firstLayer(const json &properties)
    {
        static const json none = json::object();
        if (!properties.contains("vector") || !properties["vector"].contains("layers") ||
            properties["vector"]["layers"].empty())
            return none;
        return properties["vector"]["layers"][0];
    }

    // The table the build and the refresh read: a shapefile cannot be built without its .shx
    TEST(VectorSidecars, theRequiredSidecarsComeFromTheSidecarTable)
    {
        EXPECT_EQ(requiredSidecarsOf("a/roads.shp"), (std::vector<std::string>{"roads.shx"}));
        EXPECT_EQ(requiredSidecarsOf("a/roads.SHP"), (std::vector<std::string>{"roads.shx"}));
        EXPECT_TRUE(requiredSidecarsOf("a/plan.dxf").empty());
        EXPECT_TRUE(requiredSidecarsOf("a/parcels.gml").empty());
        EXPECT_TRUE(requiredSidecarsOf("a/roads.dbf").empty());
    }

    // A shapefile uploaded file by file, .shp first: each sidecar that arrives parses the .shp again, and the add
    // of the sidecar lists the .shp in "changed". Before, only a .prj did: the .shp kept the entry of a file GDAL
    // could not open (no layers, no footprint) until its .prj came after the .shx
    TEST(VectorSidecars, aShapefileIndexedBeforeItsSidecarsIsParsedAgainWhenEachArrives)
    {
        Dataset ds(TEST_NAME);
        writeUtmShapefile(ds.path("roads.shp"));
        const fs::path stash = ds.ta.getPath("stash");
        const auto sidecars = stashSidecars(ds.path("roads.shp"), stash);
        for (const char *name : {"roads.dbf", "roads.prj", "roads.shx"})
            ASSERT_NE(std::find(sidecars.begin(), sidecars.end(), name), sidecars.end()) << name;
        const auto arrive = [&](const std::string &name) {
            fs::rename(stash / name, ds.path(name));
            return ds.addWithOptions({name});
        };

        ds.addWithOptions({"roads.shp"});
        ASSERT_FALSE(firstLayer(ds.properties("roads.shp")).contains("featureCount")) << "GDAL needs the .shx";

        // The .dbf: still no .shx, but the .shp was parsed again
        json result = arrive("roads.dbf");
        json shp = changedEntry(result, "roads.shp");
        ASSERT_FALSE(shp.is_null()) << result.dump();
        EXPECT_EQ(shp["status"], "changed");
        EXPECT_EQ(shp["type"], static_cast<int>(EntryType::Vector));

        // The .shx: the layers, without a CRS yet (no extent in WGS84, no footprint)
        result = arrive("roads.shx");
        shp = changedEntry(result, "roads.shp");
        ASSERT_FALSE(shp.is_null()) << result.dump();
        const json layer = firstLayer(shp["properties"]);
        EXPECT_EQ(layer.value("geometryType", ""), "Point") << shp.dump();
        EXPECT_EQ(layer.value("featureCount", -1), 3) << shp.dump();
        EXPECT_FALSE(layer.contains("extent")) << shp.dump();
        EXPECT_EQ(shp["hash"], getEntry(ds.db.get(), "roads.shp")->hash);
        EXPECT_EQ(firstLayer(ds.properties("roads.shp")), layer) << "the index has what the add reported";

        // Built now (the build of the .shx is the one of the .shp): the attributes, in no CRS
        build(ds.db.get(), "roads.shx", "");
        ASSERT_TRUE(isBuildComplete(ds.db.get(), "roads.shp"));
        EXPECT_EQ(readLayer(ds.gpkgOf("roads.shp")).fields, 1);

        // The .prj: the CRS (UTM 32N), so an extent in WGS84 in Milan and a footprint; the build without it is gone
        result = arrive("roads.prj");
        shp = changedEntry(result, "roads.shp");
        ASSERT_FALSE(shp.is_null()) << result.dump();
        const json extent = firstLayer(shp["properties"]).value("extent", json::array());
        ASSERT_EQ(extent.size(), 4u) << shp.dump();
        EXPECT_NEAR(extent[0].get<double>(), 9.18, 0.02);
        EXPECT_NEAR(extent[1].get<double>(), 45.45, 0.02);
        EXPECT_FALSE(getEntry(ds.db.get(), "roads.shp")->polygon_geom.empty());
        EXPECT_FALSE(isBuildComplete(ds.db.get(), "roads.shp")) << "the build in no CRS is stale";

        build(ds.db.get(), "roads.prj", "");
        ASSERT_TRUE(isBuildComplete(ds.db.get(), "roads.shp"));
        const Layer built = readLayer(ds.gpkgOf("roads.shp"));
        EXPECT_EQ(built.fields, 1);
        EXPECT_LT(built.extent.MaxX, 180.0) << "in degrees: the build read the .prj";

        // A sidecar is never in "changed" itself, and an add of a file that gives nothing has none
        EXPECT_TRUE(changedEntry(result, "roads.prj").is_null());
        writeFile(ds.path("notes.txt"), "x");
        EXPECT_EQ(ds.addWithOptions({"notes.txt"})["changed"], json::array());
    }

    // A .dbf removed from the index (as hosts do, before they delete the file) drops the build of the shapefile,
    // which has its attributes; the next build has none
    TEST(VectorSidecars, aRemovedDbfDropsTheBuildOfItsShapefile)
    {
        Dataset ds(TEST_NAME);
        writeUtmShapefile(ds.path("roads.shp"));
        std::vector<std::string> files;
        for (const auto &f : fs::directory_iterator(ds.root))
            if (f.path().stem() == "roads")
                files.push_back(f.path().filename().string());
        ds.addWithOptions(files);
        build(ds.db.get(), "roads.shp", "");
        ASSERT_TRUE(isBuildComplete(ds.db.get(), "roads.shp"));
        ASSERT_EQ(readLayer(ds.gpkgOf("roads.shp")).fields, 1);
        const json before = ds.properties("roads.shp");

        removeFromIndex(ds.db.get(), {ds.path("roads.dbf").string()});
        EXPECT_FALSE(isBuildComplete(ds.db.get(), "roads.shp")) << "the attributes of the build are gone";
        EXPECT_EQ(ds.properties("roads.shp"), before) << "the layers do not depend on the .dbf";
        fs::remove(ds.path("roads.dbf"));

        build(ds.db.get(), "roads.shp", "");
        ASSERT_TRUE(isBuildComplete(ds.db.get(), "roads.shp"));
        EXPECT_EQ(readLayer(ds.gpkgOf("roads.shp")).fields, 0);
    }

    // A shapefile renamed file by file, as a host moves files, the .shp first: once the last sidecar follows, the
    // entry is the one of the whole shapefile again (its layer has the new name) and so is what is built of it
    TEST(VectorSidecars, aShapefileRenamedBeforeItsSidecarsIsWholeWhenTheyFollow)
    {
        Dataset ds(TEST_NAME);
        writeUtmShapefile(ds.path("roads.shp"));
        const std::vector<std::string> extensions = {".shp", ".dbf", ".prj", ".shx"};
        for (const auto &extension : extensions)
            ds.addWithOptions({"roads" + extension});
        build(ds.db.get(), "roads.shp", "");
        const auto before = getEntry(ds.db.get(), "roads.shp");
        ASSERT_TRUE(before);
        ASSERT_FALSE(before->polygon_geom.empty());

        for (const auto &extension : extensions)
        {
            fs::rename(ds.path("roads" + extension), ds.path("streets" + extension));
            moveEntry(ds.db.get(), "roads" + extension, "streets" + extension);
            EXPECT_FALSE(isBuildComplete(ds.db.get(), "streets.shp")) << "built with other sidecars: " << extension;
        }

        const auto after = getEntry(ds.db.get(), "streets.shp");
        ASSERT_TRUE(after);
        json expected = before->properties;
        expected["vector"]["layers"][0]["name"] = "streets";
        EXPECT_EQ(after->properties, expected);
        EXPECT_EQ(after->polygon_geom.toWkt(), before->polygon_geom.toWkt());
        build(ds.db.get(), "streets.shp", "");
        const Layer built = readLayer(ds.gpkgOf("streets.shp"));
        EXPECT_EQ(built.fields, 1);
        EXPECT_LT(built.extent.MaxX, 180.0) << "in degrees: the build read the .prj";
    }

    // Adds the field `name` to the first layer of the shapefile `shp`: GDAL rewrites its .dbf, not the .shp
    void addField(const fs::path &shp, const char *name)
    {
        GDALDatasetH ds = GDALOpenEx(shp.string().c_str(), GDAL_OF_VECTOR | GDAL_OF_UPDATE, nullptr, nullptr,
                                     nullptr);
        ASSERT_NE(ds, nullptr);
        OGRFieldDefnH fld = OGR_Fld_Create(name, OFTString);
        EXPECT_EQ(OGR_L_CreateField(GDALDatasetGetLayer(ds, 0), fld, TRUE), OGRERR_NONE);
        OGR_Fld_Destroy(fld);
        GDALClose(ds);
    }

    // The elements of a rescan output by path, and how many times each path is there
    struct RescanRows
    {
        std::map<std::string, json> byPath;
        std::map<std::string, int> count;

        explicit RescanRows(const std::string &output)
        {
            for (const auto &row : json::parse(output))
            {
                const std::string path = row.value("path", "");
                byPath[path] = row;
                count[path]++;
            }
        }
    };

    // A .dbf replaced on disk and then rescanned (a host that rescans the file it changed, the CLI "ddb rescan"):
    // the rescan of the .dbf parses the .shp again, drops the build made with the old .dbf and lists the .shp in
    // its output, as the add of the .dbf does; the next build has the new field. The same in a rescan of the whole
    // index, which re-reads the .shp itself: it is there once, and its build is dropped all the same. Before, the
    // rescan of the .dbf left the .shp and its build as they were.
    TEST(VectorSidecars, aDbfChangedOnDiskIsTakenByTheRescanOfIt)
    {
        Dataset ds(TEST_NAME);
        writeUtmShapefile(ds.path("roads.shp"));
        ds.addWithOptions({"roads.shp", "roads.shx", "roads.dbf", "roads.prj"});
        build(ds.db.get(), "roads.shp", "");
        ASSERT_EQ(readLayer(ds.gpkgOf("roads.shp")).fields, 1);
        const std::string shpHash = getEntry(ds.db.get(), "roads.shp")->hash;

        addField(ds.path("roads.shp"), "kind");
        ASSERT_EQ(Hash::fileSHA256(ds.path("roads.shp").string()), shpHash) << "only the .dbf changed";
        RescanRows rows(rescanOutput(ds.root, {"roads.dbf"}));
        ASSERT_EQ(rows.count["roads.shp"], 1) << rows.byPath.size();
        const json &shp = rows.byPath["roads.shp"];
        EXPECT_TRUE(shp["success"].get<bool>());
        EXPECT_EQ(shp["type"], static_cast<int>(EntryType::Vector));
        EXPECT_EQ(shp["buildKey"], shpHash) << "the content of the .shp names its build";
        EXPECT_FALSE(shp["buildKeyChanged"].get<bool>());
        EXPECT_TRUE(rows.byPath["roads.dbf"]["buildKeyChanged"].get<bool>()) << "its content changed";
        EXPECT_FALSE(isBuildComplete(ds.db.get(), "roads.shp")) << "the build with the old .dbf is dropped";
        build(ds.db.get(), "roads.dbf", "");
        EXPECT_EQ(readLayer(ds.gpkgOf("roads.shp")).fields, 2) << "the field of the new .dbf";

        // The whole index
        addField(ds.path("roads.shp"), "lane");
        rows = RescanRows(rescanOutput(ds.root, {}));
        EXPECT_EQ(rows.count["roads.shp"], 1);
        EXPECT_EQ(rows.count["roads.dbf"], 1);
        EXPECT_FALSE(isBuildComplete(ds.db.get(), "roads.shp"));
        build(ds.db.get(), "roads.shp", "");
        EXPECT_EQ(readLayer(ds.gpkgOf("roads.shp")).fields, 3);
    }

    // A rescan in which no sidecar changed parses nothing else and keeps the builds: the rescan of the .dbf lists
    // the .dbf alone, the rescan of the whole index each entry once, and the output of the .shp is the one it had
    TEST(VectorSidecars, aRescanInWhichNoSidecarChangedRefreshesNothing)
    {
        Dataset ds(TEST_NAME);
        writeUtmShapefile(ds.path("roads.shp"));
        ds.addWithOptions({"roads.shp", "roads.shx", "roads.dbf", "roads.prj"});
        build(ds.db.get(), "roads.shp", "");
        const std::string version = buildFileVersion(ds.gpkgOf("roads.shp"));
        ASSERT_FALSE(version.empty());

        RescanRows rows(rescanOutput(ds.root, {"roads.dbf"}));
        EXPECT_EQ(rows.byPath.size(), 1u) << "the .dbf alone";
        EXPECT_EQ(rows.count["roads.dbf"], 1);
        EXPECT_FALSE(rows.byPath["roads.dbf"]["buildKeyChanged"].get<bool>());

        rows = RescanRows(rescanOutput(ds.root, {}));
        for (const auto &[path, count] : rows.count)
            EXPECT_EQ(count, 1) << path;
        EXPECT_EQ(rows.count["roads.shp"], 1);

        EXPECT_TRUE(isBuildComplete(ds.db.get(), "roads.shp"));
        EXPECT_EQ(buildFileVersion(ds.gpkgOf("roads.shp")), version) << "the build was kept";
    }

    // The same rule for the schema of a GML: its .xsd says what the fields are
    TEST(VectorSidecars, theSchemaOfAGmlParsesTheGmlAgain)
    {
        Dataset ds(TEST_NAME);
        GDALDriverH drv = GDALGetDriverByName("GML");
        ASSERT_NE(drv, nullptr);
        const fs::path gml = ds.path("parcels.gml");
        GDALDatasetH out = GDALCreate(drv, gml.string().c_str(), 0, 0, 0, GDT_Unknown, nullptr);
        ASSERT_NE(out, nullptr);
        OGRSpatialReferenceH srs = OSRNewSpatialReference(nullptr);
        OSRImportFromEPSG(srs, 4326);
        OSRSetAxisMappingStrategy(srs, OAMS_TRADITIONAL_GIS_ORDER);
        OGRLayerH layer = GDALDatasetCreateLayer(out, "parcels", srs, wkbPoint, nullptr);
        ASSERT_NE(layer, nullptr);
        OGRFeatureH feat = OGR_F_Create(OGR_L_GetLayerDefn(layer));
        OGRGeometryH pt = OGR_G_CreateGeometry(wkbPoint);
        OGR_G_SetPoint_2D(pt, 0, 9.18, 45.46);
        OGR_F_SetGeometry(feat, pt);
        OGR_G_DestroyGeometry(pt);
        ASSERT_EQ(OGR_L_CreateFeature(layer, feat), OGRERR_NONE);
        OGR_F_Destroy(feat);
        OSRDestroySpatialReference(srs);
        GDALClose(out);
        const fs::path stash = ds.ta.getPath("stash");
        const auto sidecars = stashSidecars(gml, stash);
        ASSERT_NE(std::find(sidecars.begin(), sidecars.end(), "parcels.xsd"), sidecars.end());

        ds.addWithOptions({"parcels.gml"});
        // GDAL may write a .gfs beside a GML it reads without its schema: that one is not the upload
        for (const auto &f : fs::directory_iterator(ds.root))
            if (f.path().extension() == ".gfs")
                fs::remove(f.path());

        fs::rename(stash / "parcels.xsd", ds.path("parcels.xsd"));
        const json result = ds.addWithOptions({"parcels.xsd"});
        const json entry = changedEntry(result, "parcels.gml");
        ASSERT_FALSE(entry.is_null()) << result.dump();
        EXPECT_EQ(entry["type"], static_cast<int>(EntryType::Vector));
        EXPECT_EQ(firstLayer(entry["properties"]).value("featureCount", -1), 1) << entry.dump();
    }

} // namespace
