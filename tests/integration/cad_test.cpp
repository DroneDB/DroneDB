/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// CAD drawings: DWG support via LibreDWG dwg2dxf; CAD CRS from the
// drawing's GEODATA or an optional same-name .prj; drawings without a CRS
// build in local coordinates (shown without a globe); honest failures; no
// orphan-.prj builds.
//
// Assets: test_data/vector/autocad/ (see LIBREDWG-ASSETS.md there). Set
// DDB_CAD_TEST_ASSETS=<folder> to use a local copy (no download). Tests that
// need the real converter skip unless dwg2dxf is discoverable
// (DDB_DWG2DXF_PATH or next to the test executable), like the Obj2Tiles
// end-to-end tests.

#include "build.h"
#include "build_manifest.h"
#include "cad.h"
#include "dbops.h"
#include "build_layout.h"
#include "ddb.h"
#include "exceptions.h"
#include "gdal_failure_counter.h"
#include "gdal_priv.h"
#include "mathutil.h"
#include "mio.h"
#include "raster_cache.h"
#include "test.h"
#include "testarea.h"
#include "testfs.h"
#include "utils.h"
#include "vector.h"
#include "vector_query.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <map>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <vector>

namespace
{

    using namespace ddb;

    const std::string kAssetBaseUrl = testDataUrl("vector/autocad/");

    fs::path cadAsset(TestArea &ta, const std::string &name)
    {
        if (const char *local = std::getenv("DDB_CAD_TEST_ASSETS"))
        {
            const fs::path src = fs::path(local) / name;
            const fs::path dst = ta.getPath(name);
            fs::copy_file(src, dst, fs::copy_options::overwrite_existing);
            return dst;
        }
        return ta.downloadTestAsset(kAssetBaseUrl + name, name);
    }

    bool converterAvailable()
    {
        return !cad::findDwg2DxfBinary().empty();
    }

#define REQUIRE_CONVERTER()                                                    \
    do                                                                         \
    {                                                                          \
        if (!converterAvailable())                                             \
            GTEST_SKIP() << "dwg2dxf not available (set DDB_DWG2DXF_PATH)";    \
    } while (0)

    struct GpkgSummary
    {
        bool opened = false;
        long long features = 0;
        OGREnvelope extent;
    };

    GpkgSummary readGpkg(const fs::path &baseDir)
    {
        GpkgSummary s;
        const auto gpkg = baseDir / "vec" / "source.gpkg";
        if (!fs::exists(gpkg))
            return s;
        GDALDatasetH ds = GDALOpenEx(gpkg.string().c_str(), GDAL_OF_VECTOR | GDAL_OF_READONLY,
                                     nullptr, nullptr, nullptr);
        if (!ds)
            return s;
        s.opened = true;
        bool first = true;
        for (int i = 0; i < GDALDatasetGetLayerCount(ds); i++)
        {
            OGRLayerH l = GDALDatasetGetLayer(ds, i);
            s.features += OGR_L_GetFeatureCount(l, TRUE);
            OGREnvelope e;
            if (OGR_L_GetExtent(l, &e, TRUE) != OGRERR_NONE)
                continue;
            if (first)
                s.extent = e;
            else
                s.extent.Merge(e);
            first = false;
        }
        GDALClose(ds);
        return s;
    }

    bool gpkgHasSrs(const fs::path &baseDir)
    {
        GDALDatasetH ds = GDALOpenEx((baseDir / "vec" / "source.gpkg").string().c_str(),
                                     GDAL_OF_VECTOR | GDAL_OF_READONLY, nullptr, nullptr, nullptr);
        if (!ds)
            return false;
        bool any = false;
        for (int i = 0; i < GDALDatasetGetLayerCount(ds); i++)
            any = any || OGR_L_GetSpatialRef(GDALDatasetGetLayer(ds, i)) != nullptr;
        GDALClose(ds);
        return any;
    }

    void expectInside(const OGREnvelope &e, double minX, double maxX, double minY, double maxY)
    {
        EXPECT_GE(e.MinX, minX);
        EXPECT_LE(e.MaxX, maxX);
        EXPECT_GE(e.MinY, minY);
        EXPECT_LE(e.MaxY, maxY);
    }

    // Milan, EPSG:32632 site in utm32n_site.dxf reprojected with its .prj
    // (measured with ogr2ogr: 9.179067..9.185477 E, 45.459376..45.463886 N).
    void expectMilanSite(const OGREnvelope &e)
    {
        expectInside(e, 9.17, 9.19, 45.45, 45.47);
    }

    // ---- a tile of an MVT pyramid, from its wire format -------------------------------------
    // GDAL lowers the resolution of a tile that is over its size limit (the layer "extent" of the
    // tile falls below 4096) before it drops features, and its reader hides both.

    uint64_t readVarint(std::string_view data, size_t &pos)
    {
        uint64_t value = 0;
        for (int shift = 0; pos < data.size(); shift += 7)
        {
            const auto byte = static_cast<uint8_t>(data[pos++]);
            value |= static_cast<uint64_t>(byte & 0x7F) << shift;
            if (!(byte & 0x80))
                break;
        }
        return value;
    }

    // The fields of one protobuf message: a varint has `value`, a length-delimited one `bytes`
    struct PbField
    {
        uint32_t number = 0;
        uint64_t value = 0;
        std::string_view bytes;
    };

    bool nextField(std::string_view data, size_t &pos, PbField &field)
    {
        if (pos >= data.size())
            return false;
        const uint64_t key = readVarint(data, pos);
        field = PbField{static_cast<uint32_t>(key >> 3), 0, {}};
        switch (key & 7)
        {
        case 0: field.value = readVarint(data, pos); break;
        case 1: pos += 8; break;
        case 2:
        {
            const size_t length = readVarint(data, pos);
            field.bytes = data.substr(pos, length);
            pos += length;
            break;
        }
        case 5: pos += 4; break;
        default: ADD_FAILURE() << "unexpected protobuf wire type"; return false;
        }
        return true;
    }

    struct MvtTile
    {
        size_t features = 0;
        size_t withStyle = 0;    // features that have the attribute OGR_STYLE
        uint32_t extent = 4096;  // the lowest extent of its layers
    };

    MvtTile readMvtTile(const fs::path &file)
    {
        std::string raw;
        const std::string vsi = "/vsigzip/" + file.string();
        VSILFILE *f = VSIFOpenL(vsi.c_str(), "rb");
        EXPECT_NE(f, nullptr) << file;
        if (!f)
            return {};
        char chunk[1 << 16];
        for (size_t n; (n = VSIFReadL(chunk, 1, sizeof(chunk), f)) > 0;)
            raw.append(chunk, n);
        VSIFCloseL(f);

        MvtTile tile;
        PbField layerField;
        size_t pos = 0;
        while (nextField(raw, pos, layerField))
        {
            if (layerField.number != 3) // layers
                continue;
            std::vector<std::string_view> features;
            std::vector<std::string> keys;
            uint32_t extent = 4096;
            PbField field;
            size_t at = 0;
            while (nextField(layerField.bytes, at, field))
            {
                if (field.number == 2) features.push_back(field.bytes);
                else if (field.number == 3) keys.emplace_back(field.bytes);
                else if (field.number == 5) extent = static_cast<uint32_t>(field.value);
            }
            tile.extent = std::min(tile.extent, extent);
            const auto styleKey = std::find(keys.begin(), keys.end(), "OGR_STYLE");
            for (const auto &feature : features)
            {
                tile.features++;
                size_t fp = 0;
                while (nextField(feature, fp, field))
                {
                    if (field.number != 2 || styleKey == keys.end()) // tags: pairs of key and value indexes
                        continue;
                    size_t tp = 0;
                    while (tp < field.bytes.size())
                    {
                        const auto key = readVarint(field.bytes, tp);
                        readVarint(field.bytes, tp);
                        if (key == static_cast<uint64_t>(styleKey - keys.begin()))
                            tile.withStyle++;
                    }
                }
            }
        }
        return tile;
    }

    // Every tile of the pyramid in `mvt` by its "z/x/y"
    std::map<std::string, MvtTile> readMvtTiles(const fs::path &mvt)
    {
        std::map<std::string, MvtTile> tiles;
        for (const auto &f : fs::recursive_directory_iterator(mvt))
            if (f.path().extension() == ".pbf")
            {
                // z/x/y on every platform: Windows paths separate with backslashes
                std::string name = io::toUtf8(fs::relative(f.path(), mvt).replace_extension());
                std::replace(name.begin(), name.end(), '\\', '/');
                tiles[name] = readMvtTile(f.path());
            }
        return tiles;
    }

    // The style string of the feature of a GeoPackage whose Text field is `text`: "" for a feature
    // without one, nullopt when the feature or the OGR_STYLE column is missing
    std::optional<std::string> gpkgStyleOfText(const fs::path &baseDir, const std::string &text)
    {
        GDALDatasetUniquePtr ds(GDALDataset::Open((baseDir / "vec" / "source.gpkg").string().c_str(),
                                                  GDAL_OF_VECTOR | GDAL_OF_READONLY));
        if (!ds || ds->GetLayerCount() == 0)
            return std::nullopt;
        OGRLayer *layer = ds->GetLayer(0);
        const int style = layer->GetLayerDefn()->GetFieldIndex("OGR_STYLE");
        if (style < 0 || layer->SetAttributeFilter(("Text = '" + text + "'").c_str()) != OGRERR_NONE)
            return std::nullopt;
        const OGRFeatureUniquePtr feature(layer->GetNextFeature());
        if (!feature)
            return std::nullopt;
        return feature->IsFieldSetAndNotNull(style) ? feature->GetFieldAsString(style) : std::string();
    }

    // A DXF of `count` texts of different heights, angles and colours within a 100 m square of
    // UTM 32N: every one has its own style string, which a tile pays for
    void writeTextDrawing(const fs::path &dxf, int count)
    {
        std::mt19937 random(7);
        const auto between = [&random](double lo, double hi) {
            return std::uniform_real_distribution<double>(lo, hi)(random);
        };
        std::ofstream out(dxf, std::ios::binary);
        out << "0\nSECTION\n2\nHEADER\n9\n$ACADVER\n1\nAC1015\n9\n$INSUNITS\n70\n6\n0\nENDSEC\n"
               "0\nSECTION\n2\nENTITIES\n";
        for (int i = 0; i < count; i++)
        {
            std::string text;
            for (int c = 0, n = 1 + static_cast<int>(random() % 5); c < n; c++)
                text += static_cast<char>('a' + random() % 26);
            out << "0\nTEXT\n8\n0\n62\n" << 1 + random() % 255 << "\n10\n" << 500000 + between(0, 100)
                << "\n20\n" << 5030000 + between(0, 100) << "\n30\n0\n40\n" << between(0.1, 2) << "\n1\n"
                << text << "\n50\n" << between(0, 360) << "\n";
        }
        out << "0\nENDSEC\n0\nEOF\n";
    }

    std::string buildError(const fs::path &input, const fs::path &out)
    {
        try
        {
            buildVector(input.string(), out.string());
        }
        catch (const AppException &e)
        {
            return e.what();
        }
        return "";
    }

    // ---------------------------------------------------------------- DWG

    // A modern (R2018) DWG builds like any other vector (the bundled GDAL has
    // no DWG reader: the build goes through dwg2dxf).
    TEST(cadVector, DwgBuildsVectorArtifacts)
    {
        REQUIRE_CONVERTER();
        TestArea ta(TEST_NAME, true);
        const auto dwg = cadAsset(ta, "example_2018.dwg");
        cadAsset(ta, "example_2018.prj");
        const auto out = ta.getPath("build");

        {
            // A DWG block with a hatch is a GEOMETRYCOLLECTION holding a
            // MULTISURFACE: the MVT writer rejected it tile by tile (and the
            // Windows test process died there) until it was normalized.
            GdalFailureCounter failures;
            ASSERT_NO_THROW(buildVector(dwg.string(), out.string()));
            EXPECT_EQ(failures.value(), 0) << "GDAL reported failures while building";
        }
        const auto s = readGpkg(out);
        ASSERT_TRUE(s.opened);
        // 125 = what stock GDAL reads from LibreDWG 0.14's DXF (127 with the
        // fit-point SPLINE patch, see DwgFitPointSplinesSurvive).
        EXPECT_GE(s.features, 125);
        expectInside(s.extent, -180, 180, -90, 90);
        EXPECT_TRUE(fs::exists(out / "mvt" / "metadata.json"));

        // The DXF the converter made is kept as the drawing of the build, and GDAL opens it. It is
        // the only DXF, and nothing else of the conversion is left beside the outputs.
        const auto dxf = out / "vec" / "drawing.dxf";
        ASSERT_TRUE(fs::exists(dxf));
        GDALDatasetUniquePtr drawing(GDALDataset::Open(dxf.string().c_str(), GDAL_OF_VECTOR | GDAL_OF_READONLY));
        ASSERT_NE(drawing, nullptr);
        ASSERT_GT(drawing->GetLayerCount(), 0);
        EXPECT_NE(OGRFeatureUniquePtr(drawing->GetLayer(0)->GetNextFeature()), nullptr);
        std::vector<fs::path> dxfs;
        for (const auto &f : fs::recursive_directory_iterator(out))
        {
            if (f.path().extension() == ".dxf")
                dxfs.push_back(f.path());
        }
        EXPECT_EQ(dxfs, (std::vector<fs::path>{dxf}));
        std::vector<std::string> folders;
        for (const auto &f : fs::directory_iterator(out))
            folders.push_back(f.path().filename().string());
        std::sort(folders.begin(), folders.end());
        EXPECT_EQ(folders, (std::vector<std::string>{"mvt", "vec"}));
    }

    // Nothing of a DWG build is left when it stops before it publishes (the files it read changed,
    // the run was canceled): not the drawing.dxf, not the staging folder, not the conversion
    TEST(cadVector, DwgBuildThatStopsBeforePublishLeavesNothing)
    {
        REQUIRE_CONVERTER();
        TestArea ta(TEST_NAME, true);
        const auto dwg = cadAsset(ta, "example_2018.dwg");
        cadAsset(ta, "example_2018.prj");
        const auto out = ta.getPath("build");

        BuildOptions options;
        options.beforePublish = [] { throw BuildInputsChangedException("changed"); };
        EXPECT_THROW(buildVector(dwg.string(), out.string(), false, options), BuildInputsChangedException);
        EXPECT_TRUE(fs::is_empty(out));
    }

    // Parity with AutoCAD's own DXF of the same drawing (127 features).
    // LibreDWG writes fit-point-only SPLINEs, which stock GDAL drops (2 of 127);
    // vcpkg-overlays/gdal makes the DXF driver read them.
    TEST(cadVector, DwgFitPointSplinesSurvive)
    {
        REQUIRE_CONVERTER();
        TestArea ta(TEST_NAME, true);
        const auto dwg = cadAsset(ta, "example_2018.dwg");
        cadAsset(ta, "example_2018.prj");
        const auto ref = cadAsset(ta, "example_2018.autocad.dxf");
        cadAsset(ta, "example_2018.autocad.prj");

        buildVector(dwg.string(), ta.getPath("dwg").string());
        buildVector(ref.string(), ta.getPath("ref").string());
        const auto a = readGpkg(ta.getPath("dwg"));
        const auto b = readGpkg(ta.getPath("ref"));
        ASSERT_TRUE(a.opened && b.opened);
        EXPECT_EQ(b.features, 127);
        EXPECT_EQ(a.features, b.features);
    }

    // dwg2dxf exits 0 on this half file but writes an unusable DXF. The build
    // must fail and say why, and leave no artifacts.
    TEST(cadVector, TruncatedDwgFailsWithActionableMessage)
    {
        REQUIRE_CONVERTER();
        TestArea ta(TEST_NAME, true);
        const auto dwg = cadAsset(ta, "example_2007_truncated.dwg");
        const auto out = ta.getPath("build");

        const auto msg = buildError(dwg, out);
        ASSERT_FALSE(msg.empty()) << "a truncated DWG must not build";
        EXPECT_NE(msg.find("DWG"), std::string::npos) << msg;
        EXPECT_EQ(msg.find("Cannot open vector source"), std::string::npos) << msg;
        EXPECT_FALSE(fs::exists(out / "vec" / "source.gpkg"));
    }

    TEST(cadVector, NotADwgFailsWithActionableMessage)
    {
        REQUIRE_CONVERTER();
        TestArea ta(TEST_NAME, true);
        const auto dwg = cadAsset(ta, "not_a_dwg.dwg");

        const auto msg = buildError(dwg, ta.getPath("build"));
        ASSERT_FALSE(msg.empty());
        EXPECT_NE(msg.find("not a valid DWG"), std::string::npos) << msg;
    }

    // Without the converter the error names the tool and the override.
    TEST(cadVector, MissingConverterIsActionable)
    {
        TestArea ta(TEST_NAME, true);
        const auto dwg = cadAsset(ta, "example_2018.dwg");
        cadAsset(ta, "example_2018.prj");

        EnvVarGuard noConverter("DDB_DWG2DXF_PATH", ta.getPath("missing/dwg2dxf").string());
        const auto msg = buildError(dwg, ta.getPath("build"));
        noConverter.restore();

        EXPECT_NE(msg.find("dwg2dxf"), std::string::npos) << msg;
        EXPECT_NE(msg.find("DDB_DWG2DXF_PATH"), std::string::npos) << msg;
    }

    // ---------------------------------------------------------------- CRS

    // GDAL's DXF driver ignores a same-name .prj; DroneDB reads it (the ArcGIS
    // convention for CAD files) instead of taking the UTM metres as degrees.
    TEST(cadVector, CadPrjSidecarSetsSourceCrs)
    {
        TestArea ta(TEST_NAME, true);
        const auto dxf = cadAsset(ta, "utm32n_site.dxf");
        cadAsset(ta, "utm32n_site.prj");
        const auto out = ta.getPath("build");

        buildVector(dxf.string(), out.string());
        const auto s = readGpkg(out);
        ASSERT_TRUE(s.opened);
        EXPECT_EQ(s.features, 4);
        expectMilanSite(s.extent);
    }

    TEST(cadVector, DwgPrjSidecarSetsSourceCrs)
    {
        REQUIRE_CONVERTER();
        TestArea ta(TEST_NAME, true);
        const auto dwg = cadAsset(ta, "utm32n_site_dwg.dwg");
        cadAsset(ta, "utm32n_site_dwg.prj");
        const auto out = ta.getPath("build");

        buildVector(dwg.string(), out.string());
        const auto s = readGpkg(out);
        ASSERT_TRUE(s.opened);
        EXPECT_EQ(s.features, 4);
        expectMilanSite(s.extent);
    }

    // No CRS (no GEODATA, no .prj) and coordinates that cannot be degrees: the
    // drawing builds in its own coordinates, like a local Obj2Tiles model. The
    // GPKG has no SRS and no MVT pyramid is made (nothing to put on a globe).
    TEST(cadVector, CadWithoutCrsBuildsLocal)
    {
        TestArea ta(TEST_NAME, true);
        const auto dxf = cadAsset(ta, "utm32n_site.dxf");
        const auto out = ta.getPath("build");

        ASSERT_NO_THROW(buildVector(dxf.string(), out.string()));
        const auto s = readGpkg(out);
        ASSERT_TRUE(s.opened);
        EXPECT_EQ(s.features, 4);
        expectInside(s.extent, 514000 - 1e-6, 514500 + 1e-6, 5034000 - 1e-6, 5034500 + 1e-6);
        EXPECT_FALSE(gpkgHasSrs(out));
        EXPECT_FALSE(fs::exists(out / "mvt"));
    }

    // ---------------------------------------------------------------- style

    // The style string of every CAD feature (colour, text, angle, height) is in the GeoPackage,
    // also of a drawing in its own coordinates
    TEST(cadVector, GpkgCarriesTheStyleOfEveryFeature)
    {
        TestArea ta(TEST_NAME, true);
        const auto out = ta.getPath("build");
        buildVector(cadAsset(ta, "floor_plan_m.dxf").string(), out.string());

        const auto label = gpkgStyleOfText(out, "U1");
        ASSERT_TRUE(label.has_value()) << "no OGR_STYLE column, or no text U1";
        EXPECT_NE(label->find("LABEL("), std::string::npos) << *label;
        EXPECT_NE(label->find("t:\"U1\""), std::string::npos) << *label;
    }

    // The tiles of a georeferenced drawing carry the style of each feature, and their TileJSON
    // lists the attribute
    TEST(cadVector, MvtFeaturesCarryTheStyle)
    {
        TestArea ta(TEST_NAME, true);
        const auto out = ta.getPath("build");
        cadAsset(ta, "utm32n_site_styled.prj");
        buildVector(cadAsset(ta, "utm32n_site_styled.dxf").string(), out.string());
        const auto tiles = readMvtTiles(out / "mvt");
        ASSERT_FALSE(tiles.empty());
        for (const auto &[name, tile] : tiles)
        {
            SCOPED_TRACE(name);
            EXPECT_GT(tile.features, 0u);
            EXPECT_EQ(tile.withStyle, tile.features);
        }

        std::ifstream tileJson(out / "mvt" / "metadata.json");
        const std::string json((std::istreambuf_iterator<char>(tileJson)), std::istreambuf_iterator<char>());
        EXPECT_NE(json.find("OGR_STYLE"), std::string::npos);
    }

    // A style string makes a tile larger, and a tile over its size limit loses resolution and then
    // features, texts first. The tiles of texts that fit without the style must keep all of them,
    // at full resolution, with it.
    TEST(cadVector, TextsOfATileKeepTheirResolutionWithTheirStyle)
    {
        constexpr int texts = 30000;
        TestArea ta(TEST_NAME, true);
        const auto dxf = ta.getPath("texts.dxf");
        writeTextDrawing(dxf, texts);
        fs::copy_file(cadAsset(ta, "utm32n_site.prj"), ta.getPath("texts.prj"));
        const auto out = ta.getPath("build");

        buildVector(dxf.string(), out.string());
        const auto tiles = readMvtTiles(out / "mvt");
        // The whole drawing is one tile at the lowest zoom
        const auto whole = tiles.find("0/0/0");
        ASSERT_NE(whole, tiles.end());
        EXPECT_EQ(whole->second.features, static_cast<size_t>(texts));
        for (const auto &[name, tile] : tiles)
        {
            SCOPED_TRACE(name);
            EXPECT_EQ(tile.extent, 4096u);
            EXPECT_EQ(tile.withStyle, tile.features);
        }
    }

    // The Hub's local (no globe) viewer reads the features of a local drawing
    // through OGC API Features -> queryVector: they must come back in drawing
    // coordinates instead of failing on the missing SRS.
    TEST(cadVector, LocalGpkgIsQueryableInDrawingCoordinates)
    {
        TestArea ta(TEST_NAME, true);
        const auto dxf = cadAsset(ta, "utm32n_site.dxf");
        // The queries read the GeoPackage of a build, in the build folder of its dataset
        const auto out = ta.getPath("dataset") / DDB_FOLDER / DDB_BUILD_PATH /
                         "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
        buildVector(dxf.string(), out.string());

        VectorQuery query;
        query.maxFeatures = 1000;
        query.outputFormat = "geojson";
        const auto geojson = json::parse(queryVector((out / "vec" / "source.gpkg").string(), query));
        ASSERT_EQ(geojson["features"].size(), 4u);
        bool sawPoint = false;
        for (const auto &f : geojson["features"])
            if (f["geometry"]["type"] == "MultiPoint")
            {
                sawPoint = true;
                EXPECT_NEAR(f["geometry"]["coordinates"][0][0].get<double>(), 514100.0, 1e-6);
                EXPECT_NEAR(f["geometry"]["coordinates"][0][1].get<double>(), 5034100.0, 1e-6);
            }
        EXPECT_TRUE(sawPoint);
    }

    // AutoCAD/Civil 3D store the drawing's coordinate system in a GEODATA
    // object; dwg2dxf keeps it in the DXF, GDAL ignores it. Coordinate type 2
    // + EPSG alias -> that CRS, no .prj needed.
    TEST(cadVector, CadGeodataSetsCrs)
    {
        TestArea ta(TEST_NAME, true);
        const auto dxf = cadAsset(ta, "utm32n_site_geodata.dxf");
        const auto out = ta.getPath("build");

        buildVector(dxf.string(), out.string());
        const auto s = readGpkg(out);
        ASSERT_TRUE(s.opened);
        EXPECT_EQ(s.features, 4);
        expectMilanSite(s.extent);
        EXPECT_TRUE(fs::exists(out / "mvt" / "metadata.json"));
    }

    // GEODATA type 1 (local grid): the design point of the drawing is the reference
    // point of the coordinate system. The site drawing, its GEODATA turned
    // into a local grid, lands where the projected grid put it, or 1 km east of it
    // when its design point moves 1 km west.
    TEST(cadVector, CadGeodataLocalGridPlacesTheDrawing)
    {
        TestArea ta(TEST_NAME, true);
        const auto grid = cadAsset(ta, "utm32n_site_geodata.dxf");
        std::ifstream in(grid.string(), std::ios::binary);
        const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        const std::string geoData = "AcDbGeoData\n 90\n2\n330\n0\n 70\n2\n 10\n514000.0\n";
        ASSERT_NE(text.find(geoData), std::string::npos);

        const auto variant = [&](const std::string &name, const std::string &designX) {
            std::string t = text;
            t.replace(t.find(geoData), geoData.size(),
                      "AcDbGeoData\n 90\n2\n330\n0\n 70\n1\n 10\n" + designX + "\n");
            const auto path = ta.getPath(name);
            std::ofstream(path.string(), std::ios::binary) << t;
            return path;
        };

        buildVector(grid.string(), ta.getPath("grid").string());
        buildVector(variant("same.dxf", "514000.0").string(), ta.getPath("same").string());
        buildVector(variant("west.dxf", "513000.0").string(), ta.getPath("west").string());
        const auto g = readGpkg(ta.getPath("grid"));
        const auto same = readGpkg(ta.getPath("same"));
        const auto east = readGpkg(ta.getPath("west"));
        ASSERT_TRUE(g.opened && same.opened && east.opened);

        EXPECT_NEAR(same.extent.MinX, g.extent.MinX, 1e-9);
        EXPECT_NEAR(same.extent.MaxY, g.extent.MaxY, 1e-9);
        const double kmInDegrees = 1000.0 / (111320.0 * std::cos(45.46 * ddb::kPi / 180.0));
        EXPECT_NEAR(east.extent.MinX - g.extent.MinX, kmInDegrees, 2e-4);
        EXPECT_NEAR(east.extent.MinY, g.extent.MinY, 2e-4);
    }

    // The lon/lat assumption is for DXF only. A DWG is written by CAD software,
    // which stores GEODATA when the drawing is georeferenced; a DWG without CRS
    // that fits in +-180/+-90 is a design drawing (all 6 such samples were).
    TEST(cadVector, DwgWithoutCrsInsideLonLatBuildsLocal)
    {
        REQUIRE_CONVERTER();
        TestArea ta(TEST_NAME, true);
        const auto dwg = cadAsset(ta, "small_drawing_dwg.dwg");
        const auto out = ta.getPath("build");

        ASSERT_NO_THROW(buildVector(dwg.string(), out.string()));
        EXPECT_TRUE(fs::exists(out / "vec" / "local.json"));
        EXPECT_FALSE(fs::exists(out / "mvt"));
        EXPECT_FALSE(gpkgHasSrs(out));
    }

    // A DXF of a GIS export (unit inches, the writer default) without a CRS and with coordinates
    // that fit in lon/lat keeps the EPSG:4326 assumption.
    TEST(cadVector, DxfWithoutCrsInsideLonLatAssumesWgs84)
    {
        TestArea ta(TEST_NAME, true);
        const auto dxf = cadAsset(ta, "civil_war_by_campaign.dxf");
        const auto out = ta.getPath("build");

        buildVector(dxf.string(), out.string());
        EXPECT_TRUE(fs::exists(out / "mvt" / "metadata.json"));
        EXPECT_TRUE(gpkgHasSrs(out));
    }

    // A .prj with a local (engineering) CRS keeps a drawing off the map on purpose,
    // overriding the lon/lat assumption.
    TEST(cadVector, LocalPrjForcesLocal)
    {
        TestArea ta(TEST_NAME, true);
        const auto dxf = cadAsset(ta, "small_drawing_local.dxf");
        cadAsset(ta, "small_drawing_local.prj");
        const auto out = ta.getPath("build");

        buildVector(dxf.string(), out.string());
        EXPECT_TRUE(fs::exists(out / "vec" / "local.json"));
        EXPECT_FALSE(fs::exists(out / "mvt"));
    }

    // ------------------------------------------------------- index / sidecars

    class CadIndex : public ::testing::Test
    {
    protected:
        void SetUp() override
        {
            // Unique area per run: initIndex refuses an existing .ddb.
            ta = std::make_unique<TestArea>(
                TEST_NAME + "-" +
                std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
            root = ta->getPath("");
            ddb::initIndex(root.string());
            db = ddb::open(root.string(), true);
        }
        void TearDown() override
        {
            db.reset();
            ta.reset();
        }
        fs::path buildDirOf(const std::string &path)
        {
            Entry e;
            EXPECT_TRUE(loadEntry(db.get(), path, e));
            return db->buildDirectory() / e.hash;
        }

        std::unique_ptr<TestArea> ta;
        fs::path root;
        std::unique_ptr<Database> db;
    };

    // The CRS rule also decides the index-time footprint the Hub uses to pick
    // map/globe vs local viewer (a DXF without CRS must not get its metres
    // stored as a "WGS84" polygon).
    TEST_F(CadIndex, CadIndexFootprintFollowsCrs)
    {
        const auto geo = cadAsset(*ta, "utm32n_site_geodata.dxf");
        const auto local = cadAsset(*ta, "utm32n_site.dxf");
        ddb::addToIndex(db.get(), {geo.string(), local.string()});

        Entry g, l;
        ASSERT_TRUE(loadEntry(db.get(), "utm32n_site_geodata.dxf", g));
        ASSERT_TRUE(loadEntry(db.get(), "utm32n_site.dxf", l));

        ASSERT_FALSE(g.polygon_geom.empty());
        for (int i = 0; i < g.polygon_geom.size(); i++)
        {
            const auto pt = g.polygon_geom.getPoint(i);
            EXPECT_TRUE(pt.x > 9.17 && pt.x < 9.19 && pt.y > 45.45 && pt.y < 45.47)
                << pt.x << "," << pt.y;
        }
        EXPECT_NE(g.properties.value("georeferenced", true), false);

        EXPECT_TRUE(l.polygon_geom.empty());
        EXPECT_EQ(l.properties.value("georeferenced", true), false);
    }

    // The index records where the CRS came from, for the Hub (assumed WGS84 is
    // shown as such), and the metres of a unit of a georeferenced drawing.
    TEST_F(CadIndex, CrsSourceRecordedForAssumedAndLocalPrj)
    {
        const auto assumed = cadAsset(*ta, "civil_war_by_campaign.dxf");
        const auto forced = cadAsset(*ta, "small_drawing_local.dxf");
        const auto prj = cadAsset(*ta, "small_drawing_local.prj");
        ddb::addToIndex(db.get(), {assumed.string(), forced.string(), prj.string()});

        Entry a, f;
        ASSERT_TRUE(loadEntry(db.get(), "civil_war_by_campaign.dxf", a));
        ASSERT_TRUE(loadEntry(db.get(), "small_drawing_local.dxf", f));
        EXPECT_EQ(a.properties["vector"]["crs"].value("source", ""), "lonlat");
        EXPECT_EQ(a.properties["vector"]["crs"].value("metresPerUnit", 0.0), 111320.0);
        EXPECT_EQ(a.properties.value("georeferenced", false), true);
        EXPECT_FALSE(a.polygon_geom.empty());

        EXPECT_EQ(f.properties["vector"]["crs"].value("source", ""), "prj");
        EXPECT_EQ(f.properties["vector"]["crs"].value("label", ""), "local");
        EXPECT_EQ(f.properties.value("georeferenced", true), false);
        EXPECT_FALSE(f.properties["vector"]["crs"].contains("metresPerUnit"));
        EXPECT_TRUE(f.polygon_geom.empty());
    }

    // What the index says of a drawing without a coordinate system depends on its unit: lon/lat
    // is assumed only for an ASCII DXF without a unit or in inches (the default of GIS tools)
    // whose extent fits in +-180/+-90, never for a DXF in mm or m or a binary one, whose extents
    // fit too. The Z values decide the 3D flag, and a georeferenced drawing records the metres of
    // its unit.
    TEST_F(CadIndex, CadIndexRecordsCrsUnitGateAndThreeDimensions)
    {
        struct Row
        {
            const char *file;
            const char *prj; // sidecar copied beside it, or nullptr
            bool georeferenced;
            const char *source;
            bool is3d;
            double metresPerUnit; // 0: none
            // A copy of this asset, with these changes, is `file`
            const char *from = nullptr;
            const char *insUnits = nullptr; // the $INSUNITS of the copy
            bool bom = false;               // the copy starts with a UTF-8 byte order mark
        };
        const Row rows[] = {
            {"small_drawing.dxf", nullptr, false, "none", false, 0},           // mm
            {"floor_plan_m.dxf", nullptr, false, "none", false, 0},            // m
            {"floor_plan_m_binary.dxf", nullptr, false, "none", false, 0},     // binary DXF
            {"cube.dxf", "cube.prj", false, "prj", true, 0},                   // local .prj, Z 0 and 1
            {"utm32n_site.dxf", "utm32n_site.prj", true, "prj", false, 1.0},   // projected metres
            // Unitless, inside +-180/+-90
            {"floor_plan_unitless.dxf", nullptr, true, "lonlat", false, 111320.0, "floor_plan_m.dxf", "0"},
            // Inches, but metres of UTM outside +-180/+-90
            {"utm32n_site_inches.dxf", nullptr, false, "none", false, 0, "utm32n_site.dxf", "1"},
            // m: the byte order mark does not hide the header
            {"floor_plan_m_bom.dxf", nullptr, false, "none", false, 0, "floor_plan_m.dxf", nullptr, true},
        };

        std::vector<std::string> files;
        for (const auto &r : rows)
        {
            if (r.from)
            {
                std::ifstream in(cadAsset(*ta, r.from), std::ios::binary);
                std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                if (r.insUnits)
                {
                    // The value is the line after the group code line that follows the variable name
                    const auto name = text.find("$INSUNITS");
                    ASSERT_NE(name, std::string::npos) << r.from;
                    const auto value = text.find('\n', text.find('\n', name) + 1) + 1;
                    text.replace(value, text.find_first_of("\r\n", value) - value, r.insUnits);
                }
                if (r.bom) text.insert(0, "\xEF\xBB\xBF");
                std::ofstream(ta->getPath(r.file), std::ios::binary) << text;
                files.push_back(ta->getPath(r.file).string());
            }
            else
                files.push_back(cadAsset(*ta, r.file).string());
            if (r.prj) files.push_back(cadAsset(*ta, r.prj).string());
        }
        ddb::addToIndex(db.get(), files);

        for (const auto &r : rows)
        {
            SCOPED_TRACE(r.file);
            Entry e;
            ASSERT_TRUE(loadEntry(db.get(), r.file, e));
            const auto &vector = e.properties["vector"];
            EXPECT_EQ(e.properties.value("georeferenced", !r.georeferenced), r.georeferenced);
            EXPECT_EQ(vector["crs"].value("source", ""), r.source);
            EXPECT_EQ(vector.value("is3d", !r.is3d), r.is3d);
            EXPECT_EQ(vector["crs"].value("metresPerUnit", 0.0), r.metresPerUnit);
            EXPECT_EQ(e.polygon_geom.empty(), !r.georeferenced);
        }
    }

    // The .prj is optional, but adding one later re-parses the drawing and
    // rebuilds it with that CRS (the sidecar mechanism of .dbf/.shx).
    TEST_F(CadIndex, PrjSidecarRebuildsCadEntry)
    {
        const auto dxf = cadAsset(*ta, "utm32n_site.dxf");
        ddb::addToIndex(db.get(), {dxf.string()});
        ddb::build(db.get(), "utm32n_site.dxf", "");
        // Local first: complete without an MVT pyramid.
        EXPECT_TRUE(isBuildComplete(db.get(), "utm32n_site.dxf"));
        EXPECT_TRUE(fs::exists(buildDirOf("utm32n_site.dxf") / "vec" / "local.json"));

        const auto prj = cadAsset(*ta, "utm32n_site.prj");
        ddb::addToIndex(db.get(), {prj.string()});
        ASSERT_TRUE(isBuildable(db.get(), "utm32n_site.prj"));
        ddb::build(db.get(), "utm32n_site.prj", "");

        EXPECT_TRUE(isBuildComplete(db.get(), "utm32n_site.dxf"));
        const auto s = readGpkg(buildDirOf("utm32n_site.dxf"));
        ASSERT_TRUE(s.opened);
        expectMilanSite(s.extent);

        // The main entry is re-parsed: it now has a WGS84 footprint.
        Entry e;
        ASSERT_TRUE(loadEntry(db.get(), "utm32n_site.dxf", e));
        EXPECT_NE(e.properties.value("georeferenced", true), false);
        ASSERT_FALSE(e.polygon_geom.empty());
        EXPECT_GT(e.polygon_geom.getPoint(0).x, 9.17);
        EXPECT_LT(e.polygon_geom.getPoint(0).x, 9.19);
    }

    // A sidecar with no main file next to it (a .prj without .shp/.dxf/.dwg, a .dbf without .shp) is not
    // buildable (otherwise it is never "complete" and completeness sweeps re-enqueue it forever).
    TEST_F(CadIndex, OrphanSidecarsAreNotBuildable)
    {
        const std::pair<const char *, const char *> orphans[] = {{"orphan.prj", "GEOGCS[\"GCS_WGS_1984\"]"},
                                                                 {"lonely.dbf", "x"}};
        for (const auto &[name, content] : orphans)
        {
            SCOPED_TRACE(name);
            const auto file = ta->getPath(name);
            std::ofstream(file) << content;
            ddb::addToIndex(db.get(), {file.string()});

            EXPECT_FALSE(isBuildable(db.get(), name));
            EXPECT_FALSE(isBuildComplete(db.get(), name));
        }
    }

    // Removing the .prj reverts the drawing to local: footprint dropped, old
    // georeferenced artifacts retired, and the next build is local again.
    TEST_F(CadIndex, RemovingPrjRevertsToLocal)
    {
        const auto dxf = cadAsset(*ta, "utm32n_site.dxf");
        const auto prj = cadAsset(*ta, "utm32n_site.prj");
        ddb::addToIndex(db.get(), {dxf.string(), prj.string()});
        ddb::build(db.get(), "utm32n_site.dxf", "");
        ASSERT_TRUE(fs::exists(buildDirOf("utm32n_site.dxf") / "mvt" / "metadata.json"));

        // Registry order: remove from the index first, delete the file after. The
        // re-read in between must already ignore the removed .prj.
        ddb::removeFromIndex(db.get(), {prj.string()});
        Entry e;
        ASSERT_TRUE(loadEntry(db.get(), "utm32n_site.dxf", e));
        EXPECT_TRUE(e.polygon_geom.empty());
        EXPECT_EQ(e.properties.value("georeferenced", true), false);
        EXPECT_FALSE(isBuildComplete(db.get(), "utm32n_site.dxf"));
        fs::remove(prj);

        ddb::build(db.get(), "utm32n_site.dxf", "");
        EXPECT_TRUE(isBuildComplete(db.get(), "utm32n_site.dxf"));
        EXPECT_TRUE(fs::exists(buildDirOf("utm32n_site.dxf") / "vec" / "local.json"));
        EXPECT_FALSE(fs::exists(buildDirOf("utm32n_site.dxf") / "mvt"));
    }

    // A GeoPackage left open by a WFS/OGC query does not make the .prj removal
    // fail on Windows: the stale artifacts are released, then removed.
    TEST_F(CadIndex, RemovingPrjReleasesCachedVectorHandles)
    {
        const auto dxf = cadAsset(*ta, "utm32n_site.dxf");
        const auto prj = cadAsset(*ta, "utm32n_site.prj");
        ddb::addToIndex(db.get(), {dxf.string(), prj.string()});
        ddb::build(db.get(), "utm32n_site.dxf", "");
        const auto gpkg = buildDirOf("utm32n_site.dxf") / "vec" / "source.gpkg";
        ASSERT_TRUE(fs::exists(gpkg));

        RasterCache::instance().release(gpkg);
        RasterCache::instance().acquireVectorDataset(gpkg.string()); // given back idle
        ASSERT_GE(RasterCache::instance().stats().idle, 1u);

        EXPECT_NO_THROW(ddb::removeFromIndex(db.get(), {prj.string()}));
        EXPECT_FALSE(fs::exists(gpkg.parent_path()));
    }

    // ------------------------------------------------------------ cad.h units

    TEST(cadGeoData, ReadsTypeAndDefinitionFromDxf)
    {
        TestArea ta(TEST_NAME, true);
        const auto info = cad::readDxfInfo(cadAsset(ta, "utm32n_site_geodata.dxf"));
        EXPECT_EQ(info.geoDataType, 2);
        EXPECT_NE(info.geoDataDefinition.find("<Alias id=\"32632\" type=\"CoordinateSystem\">"), std::string::npos);
        EXPECT_EQ(info.insUnits, 6);
        EXPECT_EQ(cad::insUnitsName(info.insUnits), "m");

        const auto plain = cad::readDxfInfo(cadAsset(ta, "utm32n_site.dxf"));
        EXPECT_EQ(plain.geoDataType, -1);
        EXPECT_TRUE(plain.geoDataDefinition.empty());
    }

    TEST(cadGeoData, EpsgAliasOnlyForGridTypes)
    {
        const std::string xml =
            "<Dictionary><Alias id=\"1565\" type=\"Transformation\"><ObjectId>T</ObjectId>"
            "<Namespace>EPSG Code</Namespace></Alias><Alias id=\"2193\" type=\"CoordinateSystem\">"
            "<ObjectId>NZTM</ObjectId><Namespace>EPSG Code</Namespace></Alias></Dictionary>";
        EXPECT_EQ(cad::srsFromGeoData(2, xml).value_or(""), "EPSG:2193");
        EXPECT_EQ(cad::srsFromGeoData(3, xml).value_or(""), "EPSG:2193");
        // Unset (0) and local grid with reference point (1) have no usable CRS.
        EXPECT_FALSE(cad::srsFromGeoData(0, xml).has_value());
        EXPECT_FALSE(cad::srsFromGeoData(1, xml).has_value());
        // AutoCAD's default, never-configured GEODATA.
        EXPECT_FALSE(cad::srsFromGeoData(0, "").has_value());
        EXPECT_FALSE(cad::srsFromGeoData(2, "<Dictionary/>").has_value());
        // A WKT definition (older writers) is accepted as is.
        EXPECT_TRUE(cad::srsFromGeoData(2, "EPSG:32632").has_value());
    }

    TEST(cadGeoData, LocalGridIsAnAffineOfItsCoordinateSystem)
    {
        cad::DxfInfo info;
        info.geoDataType = 1;
        info.geoDataVersion = 2;
        info.geoDataDefinition = "<Dictionary><Alias id=\"32632\" type=\"CoordinateSystem\">"
                                 "<ObjectId>UTM84-32N</ObjectId><Namespace>EPSG Code</Namespace></Alias></Dictionary>";
        info.geoDesignX = 100;
        info.geoDesignY = 200;
        info.geoReferenceX = 514000;
        info.geoReferenceY = 5034000;
        const double phi = 30 * ddb::kPi / 180;
        info.geoNorthX = std::sin(phi); // the drawing's north, 30 degrees clockwise of its Y axis
        info.geoNorthY = std::cos(phi);
        info.geoUnitScale = 0.001; // millimetres

        const auto wkt = cad::srsFromGeoData(info);
        ASSERT_TRUE(wkt.has_value());
        OGRSpatialReference local, utm;
        ASSERT_EQ(local.SetFromUserInput(wkt->c_str()), OGRERR_NONE);
        utm.importFromEPSG(32632);
        local.SetAxisMappingStrategy(OAMS_TRADITIONAL_GIS_ORDER);
        utm.SetAxisMappingStrategy(OAMS_TRADITIONAL_GIS_ORDER);
        std::unique_ptr<OGRCoordinateTransformation> ct(OGRCreateCoordinateTransformation(&local, &utm));
        ASSERT_TRUE(ct);

        double x = 100, y = 200;
        ASSERT_TRUE(ct->Transform(1, &x, &y));
        EXPECT_NEAR(x, 514000, 1e-6) << "the design point is the reference point";
        EXPECT_NEAR(y, 5034000, 1e-6);

        // 1000 mm along the drawing's north is 1 m grid north
        x = 100 + 1000 * std::sin(phi);
        y = 200 + 1000 * std::cos(phi);
        ASSERT_TRUE(ct->Transform(1, &x, &y));
        EXPECT_NEAR(x, 514000, 1e-6);
        EXPECT_NEAR(y, 5034001, 1e-6);

        // Not readable: version 1 layout, no projected coordinate system
        auto old = info;
        old.geoDataVersion = 1;
        EXPECT_FALSE(cad::srsFromGeoData(old).has_value());
        auto geographic = info;
        geographic.geoDataDefinition = "EPSG:4326";
        EXPECT_FALSE(cad::srsFromGeoData(geographic).has_value());
        auto noScale = info;
        noScale.geoUnitScale = 0;
        EXPECT_FALSE(cad::srsFromGeoData(noScale).has_value());
    }

    // The Hub's "Set coordinate system" writes this as the drawing's .prj
    TEST(cadPrj, WrittenPrjReadsBackAsThatCrs)
    {
        TestArea ta(TEST_NAME, true);
        const auto dxf = cadAsset(ta, "utm32n_site.dxf");

        const auto prj = cad::prjContent("EPSG:32632");
        EXPECT_NE(prj.find("PROJCS[\"WGS_1984_UTM_Zone_32N\""), std::string::npos) << "ESRI WKT";
        std::ofstream(ta.getPath("utm32n_site.prj").string(), std::ios::binary) << prj;

        const auto out = ta.getPath("build");
        buildVector(dxf.string(), out.string());
        const auto s = readGpkg(out);
        ASSERT_TRUE(s.opened);
        expectMilanSite(s.extent);

        // "local" keeps the drawing in its own coordinates
        EXPECT_EQ(cad::prjContent("local"), "LOCAL_CS[\"Drawing\"]");
        EXPECT_EQ(cad::prjContent(" local "), "LOCAL_CS[\"Drawing\"]");
        EXPECT_THROW(cad::prjContent("EPSG:999999"), InvalidArgsException);
        EXPECT_THROW(cad::prjContent(""), InvalidArgsException);

        char *out2 = nullptr;
        ASSERT_EQ(DDBMakeCadPrj("EPSG:2193", &out2), DDBERR_NONE);
        EXPECT_NE(std::string(out2).find("NZGD_2000"), std::string::npos);
        DDBFree(out2);
        EXPECT_NE(DDBMakeCadPrj("not a crs", &out2), DDBERR_NONE);
    }

    TEST(cadGeoData, DwgVersionFromMagic)
    {
        TestArea ta(TEST_NAME, true);
        EXPECT_EQ(cad::dwgVersion(cadAsset(ta, "example_2018.dwg")), "AC1032 (R2018)");
        EXPECT_EQ(cad::dwgVersion(cadAsset(ta, "utm32n_site_dwg.dwg")), "AC1015 (R2000)");
        EXPECT_THROW(cad::dwgVersion(cadAsset(ta, "not_a_dwg.dwg")), AppException);
    }

    // A DWG is indexed through the converter too; without one the entry is
    // still indexed (no geometry) and carries the reason.
    TEST_F(CadIndex, DwgWithoutConverterIsIndexedWithWarning)
    {
        const auto dwg = cadAsset(*ta, "utm32n_site_dwg.dwg");
        EnvVarGuard noConverter("DDB_DWG2DXF_PATH", ta->getPath("missing/dwg2dxf").string());
        ddb::addToIndex(db.get(), {dwg.string()});
        noConverter.restore();

        Entry e;
        ASSERT_TRUE(loadEntry(db.get(), "utm32n_site_dwg.dwg", e));
        EXPECT_EQ(e.type, EntryType::Vector);
        EXPECT_TRUE(e.polygon_geom.empty());
        EXPECT_NE(e.properties.value("warning", "").find("dwg2dxf"), std::string::npos) << e.properties.dump();
        EXPECT_EQ(e.properties.value("warningCode", ""), "dwg-converter-missing") << e.properties.dump();
    }

    TEST_F(CadIndex, DwgIndexedLocalAndWithPrj)
    {
        if (!converterAvailable())
            GTEST_SKIP() << "dwg2dxf not available (set DDB_DWG2DXF_PATH)";
        const auto dwg = cadAsset(*ta, "utm32n_site_dwg.dwg");
        ddb::addToIndex(db.get(), {dwg.string()});
        Entry e;
        ASSERT_TRUE(loadEntry(db.get(), "utm32n_site_dwg.dwg", e));
        EXPECT_EQ(e.properties.value("georeferenced", true), false);
        EXPECT_EQ(e.properties["vector"].value("converter", ""), "dwg2dxf");

        const auto prj = cadAsset(*ta, "utm32n_site_dwg.prj");
        ddb::addToIndex(db.get(), {prj.string()});
        ASSERT_TRUE(loadEntry(db.get(), "utm32n_site_dwg.dwg", e));
        EXPECT_NE(e.properties.value("georeferenced", true), false);
        ASSERT_FALSE(e.polygon_geom.empty());
        EXPECT_GT(e.polygon_geom.getPoint(0).x, 9.17);
        EXPECT_EQ(e.properties["vector"]["crs"].value("source", ""), "prj");
    }

    // The build lists the DXF of a DWG as an artifact of its own, which GDAL opens. A DXF is its own
    // drawing: its build has none.
    TEST_F(CadIndex, BuildListsTheDxfOfADwgOnly)
    {
        const std::pair<const char *, bool> rows[] = {{"small_drawing.dxf", false}, {"small_drawing_dwg.dwg", true}};
        for (const auto &[file, hasDxf] : rows)
        {
            SCOPED_TRACE(file);
            if (hasDxf && !converterAvailable())
                continue; // no converter: no DWG build
            ddb::addToIndex(db.get(), {cadAsset(*ta, file).string()});
            ddb::build(db.get(), file, "");

            const auto build = getBuildArtifactsJson(db.get(), {file})[0]["build"];
            EXPECT_EQ(build["state"], "complete");
            std::vector<std::string> roles;
            for (const auto &a : build["artifacts"])
                roles.push_back(a["role"]);
            EXPECT_EQ(std::count(roles.begin(), roles.end(), "vector.dxf"), hasDxf ? 1 : 0);
            EXPECT_EQ(fs::exists(buildDirOf(file) / "vec" / "drawing.dxf"), hasDxf);

            for (const auto &a : build["artifacts"])
                if (a["role"] == "vector.dxf")
                {
                    EXPECT_EQ(a["path"], "vec/drawing.dxf");
                    EXPECT_EQ(a["kind"], "file");
                    EXPECT_EQ(a["mediaType"], "image/vnd.dxf");
                    EXPECT_FALSE(a.contains("downloadName"));
                    const auto kept = fs::path(build["root"].get<std::string>()) / a["path"].get<std::string>();
                    EXPECT_NE(GDALDatasetUniquePtr(GDALDataset::Open(kept.string().c_str(),
                                                                     GDAL_OF_VECTOR | GDAL_OF_READONLY)),
                              nullptr);
                }
        }
    }

} // namespace
