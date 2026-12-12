/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef RASTER_REGION_H
#define RASTER_REGION_H

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace ddb
{

    /** The format of a render that is its pixels and not an encoded image: RGBA, 8 bits a channel,
     *  width * height * 4 bytes, rows top to bottom, straight (not premultiplied) alpha. A grey image
     *  has its grey in red, green and blue; an image without alpha has alpha 255. The pixels are
     *  those a PNG of the same render decodes to. */
    inline constexpr const char *kRgbaPixelsFormat = "rgba";

    /** The largest width and height of a region or index render, in pixels. A WCS client (GDAL,
     *  QGIS) reads a coverage at its native grid, in strips as wide as the coverage: GDAL reads a
     *  raster 13568 pixels wide in strips of 512 rows (about 28 MB). The side is not what bounds the
     *  memory of a render: kMaxRegionBytes is (a strip of 32768 x 512 pixels of 6 Float32 bands is
     *  384 MiB). A WebP holds at most 16383 pixels a side: a larger one is refused. */
    inline constexpr int kMaxRegionSide = 32768;

    /** The most raster data a region or index render warps into memory, in bytes (2 GiB): width x
     *  height x the bands of the warp x the bytes of their samples. A region render warps the raster's
     *  own type (the bands asked for, else the data bands, plus the alpha band it writes); an index
     *  render warps the bands its formula reads, and the alpha band, as Float32. Within the largest
     *  side, many bands or wide samples (8192 x 8192 x 9 bands of Float32) would hold gigabytes, so a
     *  larger request is refused before the warp. ddb-tilers holds its warp twice while it hands it
     *  over, so a render needs about twice this, plus the blocks of the raster it decodes (kept in the
     *  block cache of ddb-tilers). It also keeps the encoded output, whose size the C API returns in
     *  an int, below 2 GiB but for an incompressible GeoTIFF, which is refused with its size. */
    inline constexpr uint64_t kMaxRegionBytes = uint64_t{2} << 30;

    /** An opaque colour */
    struct RgbColor
    {
        uint8_t r = 0;
        uint8_t g = 0;
        uint8_t b = 0;
    };

    /** A rectangular area of a raster to render as an image. */
    struct RegionRequest
    {
        /// Path to the raster (any GDAL-readable format).
        std::string inputPath{};
        /// [minX, minY, maxX, maxY] in @c bboxSrs.
        std::array<double, 4> bbox{};
        /// Authority code, e.g. "EPSG:3857". Empty = "EPSG:4326".
        std::string bboxSrs{};
        /// Output size in pixels (1..kMaxRegionSide, 32768, each; 16383 for a WebP).
        int width = 0;
        int height = 0;
        /// MIME type: "image/png" | "image/jpeg" | "image/webp" | "image/tiff" | "image/geotiff",
        /// or kRgbaPixelsFormat. Empty = "image/png".
        std::string format{};
        /// The opaque colour under the image: when set, the image is composited over it, so it has
        /// no transparent pixel (PNG and WebP are written without alpha, rgba has alpha 255, JPEG
        /// shows the colour instead of white where the raster has no data). A pixel of the raster
        /// with alpha a and colour c becomes round(c * a / 255) + ((background * (255 - a) + 255) >> 8)
        /// per channel: the rounding of the 8-bit compositing of Skia, so the image is pixel for
        /// pixel the one a host composites with Skia over that colour. Not for GeoTIFF.
        std::optional<RgbColor> background{};
    };

    /** What renderRasterRegion can do besides the region. */
    struct RegionOptions
    {
        /// Target CRS authority code; empty means "same as bboxSrs". Pass the source CRS to avoid
        /// cross-projection resampling artefacts (useful for scientific multi-band data via OGC WCS).
        std::string outputCrs{};
        /// 1-based band selection (e.g. {4, 1, 2} for a false-colour NIR/R/G composite). Empty =
        /// all bands in source order.
        std::vector<int> bands{};
    };

    /**
     * Render a region of a raster as a compressed image buffer.
     *
     * @param request     The region, see @ref RegionRequest.
     * @param options     See @ref RegionOptions.
     * @param outBytes    Allocated by VSIGetMemFileBuffer (steal=TRUE);
     *                    caller frees with `VSIFree` (== `DDBVSIFree`).
     * @param outSize     Buffer size in bytes.
     */
    void renderRasterRegion(const RegionRequest &request,
                            const RegionOptions &options,
                            uint8_t **outBytes,
                            int *outSize);

    /**
     * Query a raster at a geographic point. Returns JSON.
     *
     * @param inputPath  Path to raster.
     * @param x          X coord in @p srs.
     * @param y          Y coord in @p srs.
     * @param srs        Authority code; empty = "EPSG:4326".
     * @return JSON string with bands, lon, lat, pixel.
     */
    std::string queryRasterPoint(const std::string &inputPath,
                                 double x, double y,
                                 const std::string &srs);

    /**
     * Render a spectral index (NDVI/NDRE/NDWI/SAVI/EVI) over a raster region
     * and produce a colorized RGB(A) image.
     *
     * The index is computed and colorized by the formula engine the thumbnails and
     * the tiles use (VegetationEngine, vis_render.h), over the range [-1, 1] with
     * its ramp (red, yellow, green; not a colormap clients can pick).
     *
     * The bands are those the tiles use: the sensor profile of the raster says which
     * is red, green, blue, red edge and NIR (band names, descriptions, colour
     * interpretation). A raster that names none of them, and has five data bands or
     * more, is read as R, G, B, red edge, NIR (bands 1 to 5). A raster that has not the
     * bands of an index is refused (InvalidArgsException naming them): a 4-band
     * Green, Red, Red edge, NIR raster renders NDVI, NDRE, NDWI and SAVI, not EVI
     * (which needs blue). SAVI and EVI add constants to the band values, so they are
     * for reflectance: a raster whose data is not floating point is refused. See
     * rasterIndexLayerIndices.
     *
     * A pixel is transparent in the output when a band the index reads has no value
     * (nodata, NaN), or when the alpha band, if the raster has one, is 0: alpha says
     * "no data here" for every band. A gap in a band the index does not read (the blue
     * band for NDVI) does not hide the pixel. Along the edge of an alpha band (or of
     * the raster) the output alpha is the coverage the warp made of the pixel (partial,
     * anti-aliased) and the index is that of the opaque values, not of their blend with
     * the transparent pixels beside them.
     *
     * @param request     The region: request.inputPath is the multi-band raster, and the
     *                    format is one of image/png | image/jpeg | image/webp |
     *                    image/tiff | image/geotiff.
     * @param indexName   One of: NDVI, NDRE, NDWI, SAVI, EVI (case-insensitive).
     * @param outBytes    Caller frees with DDBVSIFree.
     * @param outSize     Buffer size.
     */
    void renderRasterIndex(const RegionRequest &request,
                           const std::string &indexName,
                           uint8_t **outBytes,
                           int *outSize);

    /**
     * The indices renderRasterIndex can render from a raster, in its order (NDVI, NDRE,
     * NDWI, SAVI, EVI): the subset whose bands the raster has (named by its sensor profile,
     * or the fixed order of a raster of five bands or more) and whose data it can take (SAVI and
     * EVI need floating point). The one rule: the render refuses the others. Empty when the
     * raster has none. This is what DDBGetRasterInfo reports as "indexLayer".
     */
    std::vector<std::string> rasterIndexLayerIndices(const std::string &rasterPath);

} // namespace ddb

#endif // RASTER_REGION_H
