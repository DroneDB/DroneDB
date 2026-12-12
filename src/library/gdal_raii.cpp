/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#include "gdal_raii.h"

#include <cstring>
#include "randomutil.h"

#include <cerrno>
#include <iomanip>
#include <limits>
#include <sstream>
#include <string>
#include <utility>

#include "exceptions.h"
#include "log_forwarding.h"

namespace ddb
{
    std::string utilityNumber(double value)
    {
        std::ostringstream os;
        os << std::setprecision(17) << value;
        return os.str();
    }

    SrsPtr srsFromWkt(const char *wkt)
    {
        if (wkt == nullptr || wkt[0] == '\0')
            return nullptr;
        SrsPtr srs(OSRNewSpatialReference(nullptr));
        std::string wktCopy(wkt); // OSRImportFromWkt takes a char** it advances (it never writes)
        char *wktPtr = wktCopy.data();
        if (OSRImportFromWkt(srs.get(), &wktPtr) != OGRERR_NONE)
            return nullptr;
        OSRSetAxisMappingStrategy(srs.get(), OAMS_TRADITIONAL_GIS_ORDER);
        return srs;
    }

    SrsPtr srsFromEpsg(int epsg)
    {
        SrsPtr srs(OSRNewSpatialReference(nullptr));
        if (OSRImportFromEPSG(srs.get(), epsg) != OGRERR_NONE)
            return nullptr;
        OSRSetAxisMappingStrategy(srs.get(), OAMS_TRADITIONAL_GIS_ORDER);
        return srs;
    }

    SrsPtr srsFromProj4(const char *proj4)
    {
        if (proj4 == nullptr || proj4[0] == '\0')
            return nullptr;
        SrsPtr srs(OSRNewSpatialReference(nullptr));
        if (OSRImportFromProj4(srs.get(), proj4) != OGRERR_NONE)
            return nullptr;
        OSRSetAxisMappingStrategy(srs.get(), OAMS_TRADITIONAL_GIS_ORDER);
        return srs;
    }

    namespace
    {
        // What GDAL and PROJ say while they read a user's text as a coordinate system: a code that is
        // none ("PROJ: proj_create_from_database: crs not found: EPSG:99999") is a wrong input, which the
        // caller refuses with its own message, not a failure to log as an error. Logged at debug level
        // (a fatal error stays fatal).
        void CPL_STDCALL srsInputErrorHandler(CPLErr errorClass, CPLErrorNum errorNum, const char *message)
        {
            logfwd::gdalErrorHandler(errorClass == CE_Fatal ? CE_Fatal : CE_Debug, errorNum, message);
        }
    }

    OGRErr setSrsFromUserInput(OGRSpatialReference &srs, const char *input)
    {
        // The handler is the calling thread's, for this parse only (PROJ reports through GDAL on the
        // thread that reads): the other threads and the errors after it keep their level
        const CPLErrorStateBackuper demoted(srsInputErrorHandler);
        return srs.SetFromUserInput(input, OGRSpatialReference::SET_FROM_USER_INPUT_LIMITATIONS_get());
    }

    SrsPtr srsFromUserInput(const char *input)
    {
        if (input == nullptr || input[0] == '\0')
            return nullptr;
        SrsPtr srs(OSRNewSpatialReference(nullptr));
        if (setSrsFromUserInput(*OGRSpatialReference::FromHandle(srs.get()), input) != OGRERR_NONE)
            return nullptr;
        OSRSetAxisMappingStrategy(srs.get(), OAMS_TRADITIONAL_GIS_ORDER);
        return srs;
    }

    void requireSrsUserInput(const std::string &input, const std::string &what)
    {
        OGRSpatialReference srs;
        if (input.empty() || setSrsFromUserInput(srs, input.c_str()) != OGRERR_NONE)
            throw InvalidArgsException("Invalid " + what + ": " + input);
    }

    OGRSpatialReference horizontalSrs(const OGRSpatialReference &srs)
    {
        OGRSpatialReference horizontal(srs);
        if (horizontal.StripVertical() != OGRERR_NONE)
            throw GDALException("Cannot take the vertical part off a coordinate reference system");
        horizontal.SetAxisMappingStrategy(OAMS_TRADITIONAL_GIS_ORDER);
        return horizontal;
    }

    double verticalUnitInMeters(const OGRSpatialReference &srs)
    {
        if (!srs.IsCompound())
            return 1.0;
        const double factor = srs.GetTargetLinearUnits("VERT_CS");
        return factor > 0.0 ? factor : 1.0;
    }

    VsiMemFile::~VsiMemFile()
    {
        reset();
    }

    VsiMemFile::VsiMemFile(VsiMemFile &&other) noexcept : path_(other.release())
    {
    }

    VsiMemFile &VsiMemFile::operator=(VsiMemFile &&other) noexcept
    {
        if (this != &other)
            reset(other.release());
        return *this;
    }

    VsiMemFile VsiMemFile::unique(const std::string &prefix, const std::string &suffix)
    {
        return VsiMemFile("/vsimem/" + prefix + randomString(16) + suffix);
    }

    VsiFreePtr<GByte> stealMemFileBuffer(const std::string &path, vsi_l_offset &size)
    {
        size = 0;
        // bUnlinkAndSeize: the buffer becomes ours and the file is gone
        VsiFreePtr<GByte> data(VSIGetMemFileBuffer(path.c_str(), &size, TRUE));
        if (!data)
            size = 0;
        return data;
    }

    VsiFreePtr<GByte> stealMemFileBuffer(const std::string &path, int &size)
    {
        vsi_l_offset length = 0;
        auto data = stealMemFileBuffer(path, length);
        size = 0;
        if (!data)
            return data;
        if (length > static_cast<vsi_l_offset>(std::numeric_limits<int>::max()))
            throw GDALException("Exceeded max buf size");
        size = static_cast<int>(length);
        return data;
    }

    OutputCloseStatus closeOutput(GDALDatasetUniquePtr ds)
    {
        OutputCloseStatus result;
        if (!ds)
            return result;
        CPLErrorReset();
        errno = 0;
        const CPLErr closed = closeDataset(std::move(ds));
        result.systemError = errno;
        result.failed = closed >= CE_Failure || CPLGetLastErrorType() >= CE_Failure;
        const char *error = CPLGetLastErrorMsg();
        result.message = error && *error ? error : "<no GDAL error>";
        return result;
    }

    void closeOutputOrThrow(GDALDatasetUniquePtr ds, const std::string &what)
    {
        const auto closed = closeOutput(std::move(ds));
        if (closed.failed)
            throw GDALException("Cannot write " + what + ": " + closed.message);
    }

    void flushOrThrow(GDALDatasetH ds, const std::string &what)
    {
        CPLErrorReset();
        const CPLErr flushed = GDALFlushCache(ds);
        if (flushed >= CE_Failure || CPLGetLastErrorType() >= CE_Failure)
        {
            const char *error = CPLGetLastErrorMsg();
            throw GDALException("Cannot write " + what + ": " + (error && *error ? error : "<no GDAL error>"));
        }
    }

    void setBandColors(GDALDatasetH ds, std::initializer_list<GDALColorInterp> colors)
    {
        int band = 1;
        for (const GDALColorInterp color : colors)
        {
            if (GDALSetRasterColorInterpretation(GDALGetRasterBand(ds, band), color) != CE_None)
                throw GDALException("Cannot set the colour interpretation of band " + std::to_string(band));
            band++;
        }
    }

    void VsiMemFile::reset(std::string path) noexcept
    {
        const std::string old = std::exchange(path_, std::move(path));
        // A file that was never written, or whose buffer was stolen, is not there: no-op
        if (!old.empty())
            VSIUnlink(old.c_str());
    }

    std::string VsiMemFile::release() noexcept
    {
        return std::exchange(path_, std::string());
    }

    ScopedThreadConfigOption::ScopedThreadConfigOption(const char *key, const char *value)
        : key_(key)
    {
        const char *previous = CPLGetThreadLocalConfigOption(key, nullptr);
        if (previous)
        {
            hadPrevious_ = true;
            previous_ = previous;
        }
        CPLSetThreadLocalConfigOption(key, value);
    }

    ScopedThreadConfigOption::~ScopedThreadConfigOption()
    {
        CPLSetThreadLocalConfigOption(key_.c_str(), hadPrevious_ ? previous_.c_str() : nullptr);
    }
    uint8_t *vsiMallocCopy(const std::string &bytes)
    {
        auto *data = static_cast<uint8_t *>(VSIMalloc(bytes.empty() ? 1 : bytes.size()));
        if (data == nullptr)
            throw AppException("Cannot allocate " + std::to_string(bytes.size()) + " bytes");
        std::memcpy(data, bytes.data(), bytes.size());
        return data;
    }
}
