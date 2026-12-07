/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef RASTER_SOURCE_H
#define RASTER_SOURCE_H

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "gdal_inc.h"
#include "gdal_metadata.h"
#include "raster_utils.h"

namespace ddb
{
    namespace tilers
    {
        class Raster;
        struct WarpedImage;
    }

    /// The bands of a raster that libddb reads its values from (statistics, formulas, band values): a dataset GDAL
    /// opened (the raster helper, which reads the files of users; the renders and exports until they read through
    /// ddb-tilers) or a raster ddb-tilers reads (the host: the COG of a build, a normalized copy). Both report and
    /// read the same, so what is computed from them is the same to the bit.
    class RasterSource
    {
    public:
        virtual ~RasterSource() = default;
        /// The file the statistics are of (their sidecar goes next to it); empty when it is not a file
        virtual std::string file() const = 0;
        virtual int width() const = 0;
        virtual int height() const = 0;
        virtual int bandCount() const = 0;
        /// The NoData value of a band (1-based)
        virtual BandNodata nodata(int band) const = 0;
        /// The data type of a band
        virtual GDALDataType dataType(int band) const = 0;
        /// Whether a band holds Float32 samples (its NoData value is compared rounded to float)
        bool isFloat32(int band) const { return dataType(band) == GDT_Float32; }
        /// GDAL's name of the colour interpretation of a band ("Red", "Gray", "Alpha", "Undefined"...)
        virtual std::string colorInterp(int band) const = 0;
        /// Whether a band is an alpha band (its colour interpretation)
        bool isAlpha(int band) const { return colorInterp(band) == "Alpha"; }
        /// The scale and offset of a band, each when it has one
        virtual std::optional<double> scale(int band) const = 0;
        virtual std::optional<double> offset(int band) const = 0;
        /// The unit type of a band, "" without one
        virtual std::string unit(int band) const = 0;
        /// The description of a band, "" without one
        virtual std::string description(int band) const = 0;
        /// An item of the default metadata domain of a band (GDALGetMetadataItem: the name in any case)
        virtual std::optional<std::string> metadataItem(int band, const std::string &name) const = 0;
        /// The metadata of the raster as GDAL lists it: the domains of the dataset, the default domain of each band
        virtual gdalmeta::RasterMetadata metadata() const = 0;
        /// The CRS of the raster as GDALGetProjectionRef gives it (WKT1 GDAL), "" without one
        virtual std::string wkt() const = 0;
        /// Whether a band has an alpha band or a mask of the dataset (not a NoData mask): the bands that have one
        /// share it (GMF_PER_DATASET)
        virtual bool hasMask(int band) const = 0;
        /// The block size of the first band
        virtual void blockSize(int &width, int &height) const = 0;
        /// The overviews of the first band (GDALGetOverviewCount)
        virtual int overviewCount() const = 0;
        /// The size of overview `index` (GDALGetOverview) of every band of `bands`; none when a band lacks it or
        /// has it in another size
        virtual std::optional<std::pair<int, int>> overviewSize(const std::vector<int> &bands, int index) const = 0;
        /// Reads `window` of `level` (0: the raster, read at outWidth x outHeight; i: overview i - 1, read pixel
        /// for pixel) of `bands` into planes of Float64 samples, one band after the other, and in `mask` (outPixels
        /// bytes, when one of the bands hasMask, else left untouched) their mask: 0 where a pixel is transparent.
        /// @throws GDALException when it cannot be read
        virtual void read(int level, const RasterWindow &window, const std::vector<int> &bands, double *samples,
                          uint8_t *mask) const = 0;
        /// The same, at full resolution, into Float32 samples
        virtual void read(const RasterWindow &window, const std::vector<int> &bands, float *samples,
                          uint8_t *mask) const = 0;

        /// The raster ddb-tilers reads when the source is one, as it is (no NoData override): its exact
        /// statistics then come from one parallel pass of ddb-tilers. Null for any other source
        virtual const tilers::Raster *tilersRaster() const { return nullptr; }
    };

    /// The source seen with the NoData value `nodata` instead of the one of every band (FR-RAS-31), as the VRT of
    /// withNodataOverride (raster_utils.h) shows a dataset: the masks follow the new value (no band keeps an alpha or
    /// a dataset mask: the NoData value decides), the samples are those of the source. It names no file, so its
    /// statistics are kept in memory only. The source must outlive it.
    std::unique_ptr<RasterSource> withNodataOverride(const RasterSource &source, double nodata);

    /// The alpha band, the dataset mask and the NoData value of each of the first `bandCount` bands of the source
    /// (detectBandNodata of a GDAL dataset)
    RasterBandNodata detectBandNodata(const RasterSource &source, int bandCount);

    /// The source of a dataset GDAL opened, which must outlive it
    std::unique_ptr<RasterSource> rasterSourceOf(GDALDatasetH ds);
    /// The source of a raster ddb-tilers reads, which must outlive it
    std::unique_ptr<RasterSource> rasterSourceOf(const tilers::Raster &raster);
    /// The source of a warp in memory (tilers::WarpedImage), as GDAL reads gdalwarp's MEM dataset: the nodata
    /// value of every band but the alpha band, the colour interpretations, an alpha band that masks the other
    /// bands of 2 or 4 when they have no nodata value (read as Byte), read pixel for pixel. The image must outlive
    /// it.
    std::unique_ptr<RasterSource> rasterSourceOf(const tilers::WarpedImage &image);

    /// The raster libddb reads for `path` (UTF-8), as raster::openInputRaster opens it, in a source that owns it: in
    /// the raster helper the file of the user, which GDAL reads; in the host the file ddb-tilers reads
    /// (tilers::Raster::openInput: the COG of a build, the normalized copy of any other raster). None when there is
    /// no raster to read. @throws what openInputRaster and tilers::Raster::openInput throw
    std::unique_ptr<RasterSource> openInputSource(const std::string &path);

    /// The value of the alpha band `band` of the source that is opaque (alphaOpaqueValue of a GDAL band): the
    /// maximum of its full-resolution pixels (a sample of 4 x 4 windows, then of 16 x 16 when it has no value above
    /// 0, then every pixel) rounded up to the all-ones value that holds it (ddbtAlphaOpaqueValue, the rule of the
    /// statistics of ddb-tilers); without a value above 0, the maximum of its type (1 for floating-point types).
    double alphaOpaqueValue(const RasterSource &source, int band);

    /// What hides the pixels of band `band` (1-based) of a source from its statistics and its values (the band
    /// statistics of a sampled stretch or of a raster GDAL reads, the values of DemContext: area statistics, value
    /// info, points, contours): only the pixels the raster shows fully opaque have a value, the rule of the exact
    /// statistics of ddb-tilers (ddbtRasterStatistics, the sidecars of a COG build). An alpha band of any type hides
    /// from every band but itself the pixels whose alpha is not its opaque value (alphaOpaqueValue); without one,
    /// and for the alpha band itself, a dataset mask hides those where it is not 255 (alphaHidesPixel,
    /// maskHidesPixel with RasterBandNodata::opaqueOnly). The NoData value is compared besides, whatever hides them.
    struct PixelOpacity
    {
        int alphaBand = 0;        // the alpha band that hides the pixels (1-based), 0 for none
        double opaqueAlpha = 0.0; // its opaque value
        int maskBand = 0;         // the band whose dataset mask hides them (no alpha band hides them), 0 for none

        bool any() const { return alphaBand > 0 || maskBand > 0; }
    };

    /// The PixelOpacity of band `band` (1-based) of the source
    PixelOpacity pixelOpacityOf(const RasterSource &source, int band);

    /// Reads into `opaque` (window.outWidth x window.outHeight bytes) the opacity of the pixels of `window` of
    /// `level` (as RasterSource::read reads it) for a band of PixelOpacity `opacity`: 255 where the raster shows the
    /// pixel fully opaque, 0 where it hides it. Every pixel is opaque when nothing hides them.
    /// @throws GDALException when it cannot be read
    void readPixelOpacity(const RasterSource &source, const PixelOpacity &opacity, int level, const RasterWindow &window,
                          uint8_t *opaque);

    /// `nodata` (of the source) for the analyses that count only the pixels the raster shows whole, the
    /// statistics and the histograms: a pixel whose alpha is not the opaque value of its band
    /// (alphaOpaqueValue), or whose dataset mask is not 255, has no value. A partly transparent pixel is
    /// an edge the overviews of a COG resampled with the transparent pixels beside it: the COGs built
    /// before their alpha band masked the overviews rang there (alphas below 0 and between 0 and 255)
    /// and averaged the zeros under the transparent pixels into the values.
    RasterBandNodata opaquePixelsOnly(const RasterSource &source, RasterBandNodata nodata);

}

#endif // RASTER_SOURCE_H
