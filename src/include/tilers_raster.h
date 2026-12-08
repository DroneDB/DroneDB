/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef TILERS_RASTER_H
#define TILERS_RASTER_H

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "copied_metadata.h"
#include "fs.h"
#include "gdal_metadata.h"
#include "geo.h"

struct ddbtRaster;

namespace ddb::raster
{
    class RequestFolder;
}

namespace ddb::tilers
{
    // A raster libddb reads in this process with ddb-tilers: the COG of a build, an artefact, a file of a
    // user ddb-tilers reads whole, or a copy of any other raster (raster::inputFileFor), the file
    // raster::openInputRaster opens with GDAL. What it reports and reads is what GDAL reports and reads of the file (ddbtRasterInfo,
    // ddbtRasterRead: nearest resampling, GDAL's choice of overview). A raster is read by several
    // threads at once.
    class Raster
    {
      public:
        // One band, as GDAL reports it
        struct Band
        {
            std::string colorInterp;     // GDALGetColorInterpretationName
            std::optional<double> nodata;
            std::optional<double> scale, offset;
            std::string unit, description;
            std::vector<std::pair<std::string, std::string>> metadata;  // the items of its default domain
            std::vector<std::array<uint8_t, 4>> colorTable;             // band 1: RGBA entries; empty: none
        };

        // The raster libddb reads for `path` (UTF-8), as raster::openInputRaster opens it: none for a
        // file that is not there or that cannot be read. Only in the host (std::logic_error in the
        // raster helper, which reads the files of users with GDAL).
        static std::unique_ptr<Raster> openInput(const std::string &path);
        // A file of libddb itself (a build output, an artefact). @throws GDALException, FSException
        static std::unique_ptr<Raster> open(const fs::path &file);
        // The same, the file opened for this raster alone and closed with it (open keeps it for the
        // next reader): for a file renamed or removed right after it is read, which Windows refuses
        // while a process holds it open. @throws GDALException, FSException
        static std::unique_ptr<Raster> openPrivate(const fs::path &file);

        ~Raster();
        Raster(const Raster &) = delete;
        Raster &operator=(const Raster &) = delete;

        // The file read: the path openInput was given, or the copy of it it reads (raster::inputFileFor)
        const fs::path &file() const { return file_; }
        int width() const { return width_; }
        int height() const { return height_; }
        int bandCount() const { return static_cast<int>(bands_.size()); }
        // The alpha band (1-based), 0 when the raster has none
        int alphaBand() const { return alphaBand_; }
        // GDAL's name of the data type ("Byte", "Float32"...)
        const std::string &dataType() const { return dataType_; }
        int blockWidth() const { return blockWidth_; }
        int blockHeight() const { return blockHeight_; }
        const Band &band(int band1) const { return bands_.at(static_cast<size_t>(band1 - 1)); }
        // The sizes (width, height) of the overviews, largest first (GDALGetOverview(band, i))
        const std::vector<std::array<int, 2>> &overviews() const { return overviews_; }
        const std::optional<std::array<double, 6>> &geoTransform() const { return geoTransform_; }
        // The CRS as WKT1 GDAL; empty without one
        const std::string &wkt() const { return wkt_; }
        // The metadata of the raster as GDAL lists it (ddbtRasterMetadata), read on the first call for the file
        // @throws GDALException
        gdalmeta::RasterMetadata metadata() const;

        // Reads the window (x, y, width, height) of `bands` (1-based) into bufWidth x bufHeight samples
        // per band, band after band, as GDAL's RasterIO reads it into Float32 or Float64; `mask`, when
        // set, receives the dataset mask (255 without one). @throws InvalidArgsException, GDALException
        void read(int x, int y, int width, int height, int bufWidth, int bufHeight, std::span<const int> bands,
                  float *out, uint8_t *mask = nullptr) const;
        void read(int x, int y, int width, int height, int bufWidth, int bufHeight, std::span<const int> bands,
                  double *out, uint8_t *mask = nullptr) const;

        // Whether `band1` has a mask that is not its NoData value (GDALGetMaskFlags with GMF_ALPHA or
        // GMF_PER_DATASET and without GMF_NODATA or GMF_ALL_VALID): the mask of the file, or the alpha band
        // of an RGBA or grey + alpha raster for its other bands. The bands that have one share it.
        bool hasMask(int band1) const;
        // Whether band 1's mask is a mask of the dataset that is neither the alpha band nor the
        // NoData value (GDALGetMaskFlags == GMF_PER_DATASET: an internal mask, which wins over an
        // alpha band)
        bool hasDatasetMask() const { return mask_ == Mask::PerDataset; }

        // read() of `bands`, and in `mask` (when one of them hasMask, else left untouched) the samples of
        // their mask band as GDAL's RasterIO reads it into Byte: 0 where a pixel is transparent.
        // @throws InvalidArgsException, GDALException
        void readMasked(int x, int y, int width, int height, int bufWidth, int bufHeight, std::span<const int> bands,
                        float *out, uint8_t *mask) const;
        void readMasked(int x, int y, int width, int height, int bufWidth, int bufHeight, std::span<const int> bands,
                        double *out, uint8_t *mask) const;
        // readMasked() of one band
        void readBand(int band1, int x, int y, int width, int height, int bufWidth, int bufHeight, float *out,
                      uint8_t *mask) const;
        void readBand(int band1, int x, int y, int width, int height, int bufWidth, int bufHeight, double *out,
                      uint8_t *mask) const;
        // The window (x, y, width, height) of level `level` (0: the raster, i: overviews()[i - 1]) of `bands`,
        // pixel for pixel, with their mask as readMasked() gives it. @throws InvalidArgsException, GDALException
        void readLevel(int level, int x, int y, int width, int height, std::span<const int> bands, double *out,
                       uint8_t *mask) const;

        // The exact statistics of a band: of its pixels that have a value (not its NoData value, not masked, finite)
        struct BandStatistics
        {
            double min = 0, max = 0, mean = 0, stdDev = 0;
            uint64_t validCount = 0, pixelCount = 0;
        };
        // The exact statistics of `bands` (1-based) in one pass of ddb-tilers over every pixel of the full
        // resolution (ddbtRasterStatistics): every band in one decode, the blocks decoded and summed on `threads`
        // threads (the calling one among them), with `nodata` instead of the NoData value of each band when set.
        // The values do not depend on the number of threads; for integer samples they are those of the sidecar of
        // a COG build. None for a band in which no pixel has a value. `progress`, when set, is told the fraction
        // done (0 to 1) on the calling thread. The pass stops when the call is canceled.
        // @throws CanceledException, InvalidArgsException, GDALException
        std::vector<std::optional<BandStatistics>> statistics(std::span<const int> bands,
                                                              const std::optional<double> &nodata, size_t threads,
                                                              const std::function<void(double)> &progress = {}) const;

        // The pixels (first and last column and row, inclusive) of the smallest window that holds every
        // pixel that may be visible: band 1 not masked (readMasked) and not its NoData value. None when
        // every pixel is transparent. The COG of a raster is padded with transparent pixels up to the
        // tiles of its zoom level, so its data is found in its outer blocks: the blocks are read one
        // row (column) of blocks at a time, inwards from each side, until one holds such a pixel.
        // @throws InvalidArgsException, GDALException
        std::optional<BoundingBox<Projected2Di>> opaqueWindow() const;

      private:
        // What GDALGetMaskFlags says of band 1
        enum class Mask
        {
            AllValid,
            PerDataset,
            Nodata,
            Alpha
        };

        Raster(ddbtRaster *handle, fs::path file);
        static std::unique_ptr<Raster> openWithFlags(const fs::path &file, unsigned int flags);
        // Calls read(bands, sampleType, out, datasetMask) for `bands` (then for the alpha band, in its own type,
        // when it is their mask), and fills `mask` as readMasked() does; `count` is the samples of a band
        template <typename T, typename Read>
        void readWithMask(std::span<const int> bands, size_t count, T *out, uint8_t *mask, const Read &read) const;

        ddbtRaster *handle_;
        fs::path file_;
        // The request folder of the copy openInput reads, removed after the file is closed
        std::unique_ptr<raster::RequestFolder> request_;
        int width_ = 0, height_ = 0;
        std::string dataType_;
        int blockWidth_ = 0, blockHeight_ = 0;
        Mask mask_ = Mask::AllValid;
        int alphaBand_ = 0;
        std::vector<Band> bands_;
        std::vector<std::array<int, 2>> overviews_;
        std::optional<std::array<double, 6>> geoTransform_;
        std::string wkt_;
    };

    // A warp of a raster into memory on a grid, as gdalwarp -of MEM -t_srs -te [-te_srs] -ts -r [-b]
    // [-dstalpha] [-dstnodata] makes it (ddbtWarpRaster)
    struct WarpRequest
    {
        std::string targetCrs;            // -t_srs (any text PROJ reads)
        std::array<double, 4> extent{};   // -te
        std::string extentCrs;            // -te_srs ("": targetCrs)
        int width = 0, height = 0;        // -ts
        bool nearest = false;             // -r near, else bilinear
        std::vector<int> bands;           // -b (1-based; none: every band but a last alpha band)
        bool dstAlpha = false;            // -dstalpha
        std::optional<double> dstNodata;  // -dstnodata
        std::string outputType;           // -ot (GDAL's name; "": the source's type)
        bool noSrcAlpha = false;          // -nosrcalpha: a last alpha band is warped as data
        bool setColorInterp = false;      // -setci: the bands named as their source bands
    };

    // The samples of a warp, held once: the buffer ddb-tilers returned, taken over as it is (released with
    // ddbtFree), or one libddb allocated (released with std::free). A warp of 8192 x 8192 pixels can be
    // gigabytes: a copy of it would double what a render holds.
    // How a SampleBuffer releases its samples: ddbtFree for those of ddb-tilers, else std::free
    struct SampleRelease
    {
        bool tilers = false;
        void operator()(uint8_t *p) const noexcept;
    };

    class SampleBuffer
    {
      public:
        SampleBuffer() = default;
        SampleBuffer(SampleBuffer &&other) noexcept;
        SampleBuffer &operator=(SampleBuffer &&other) noexcept;

        // Takes over `samples`, `size` bytes ddb-tilers returned
        static SampleBuffer fromTilers(uint8_t *samples, size_t size);
        // `size` zero bytes. @throws std::bad_alloc
        static SampleBuffer zeroed(size_t size);

        uint8_t *data() { return data_.get(); }
        const uint8_t *data() const { return data_.get(); }
        size_t size() const { return size_; }

      private:
        std::unique_ptr<uint8_t, SampleRelease> data_;
        size_t size_ = 0;
    };

    // The output of a warp: what GDAL reports of gdalwarp's MEM dataset, and its samples
    struct WarpedImage
    {
        int width = 0, height = 0;
        std::string dataType;                            // GDAL's name ("Byte", "Float32"...)
        std::array<double, 6> geoTransform{};
        std::string wkt;                                 // the CRS (WKT1 GDAL)
        std::vector<std::string> colorInterp;            // one per band
        std::optional<double> nodata;                    // of every band but the alpha band
        int alphaBand = 0;                               // 1-based, 0 when there is none
        std::vector<std::array<uint8_t, 4>> colorTable;  // of band 1 (RGBA), empty when it has none
        SampleBuffer pixels;                             // band after band, rows of width samples

        int bandCount() const { return static_cast<int>(colorInterp.size()); }
        size_t sampleSize() const;
        // The samples of band `band1`
        const uint8_t *band(int band1) const;
        // The samples of band `band1` as T: float or double (GDALCopyWords to Float32 or Float64)
        template <typename T> void readBand(int band1, std::vector<T> &out) const;
        // `count` samples of band `band1` from sample `first` (row after row) as T, into `out`: a part of
        // readBand, so a large image is converted a piece at a time
        template <typename T> void readSamples(int band1, size_t first, size_t count, T *out) const;
    };

    // Warps `file` (a file of libddb: Raster::file()). @throws InvalidArgsException, GDALException
    WarpedImage warp(const fs::path &file, const WarpRequest &request);

    // How writeGeoTiff writes an image
    struct GeoTiffOptions
    {
        std::string crs;          // a CRS with an EPSG code; empty: the image is not georeferenced
        bool compress = true;     // DEFLATE (with the predictor of its type), else none
        CopiedMetadata metadata;  // what it takes from the raster it was made from
    };

    // Writes `image` to `output`, a tiled GeoTIFF that GDAL reads as it reads gdalwarp's GeoTIFF of the
    // same warp: the samples, the colour interpretations, the nodata value, the colour table of band 1
    // and the metadata of the options. @throws InvalidArgsException, GDALException
    void writeGeoTiff(const WarpedImage &image, const fs::path &output, const GeoTiffOptions &options);
}

#endif // TILERS_RASTER_H
