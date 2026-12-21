/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef CRS_NAMES_H
#define CRS_NAMES_H

#include <optional>
#include <string>
#include <vector>

namespace ddb::crsutil
{
    // The projected CRS of the PROJ database by their names: what a name left in the bytes of a file says
    // (the keys of a GeoTIFF hold the name of its CRS as text).

    // A projected CRS found by its name
    struct NamedCrs
    {
        std::string name;       // as the PROJ database writes it
        std::string definition; // "EPSG:2193": what setSrsFromUserInput reads
    };

    // The one CRS that all the `definitions` ("EPSG:2193", "IGNF:LAMB93": what setSrsFromUserInput reads) are, when
    // they are the same CRS (OGRSpatialReference::IsSame): the EPSG one, else the first. Nothing when they are
    // different CRS, when one cannot be read, and for none.
    std::optional<std::string> commonCrs(const std::vector<std::string> &definitions);

    // The projected CRS whose name is `name` (the same letters, upper and lower case included), when
    // exactly one non-deprecated projected CRS of the database has it. A CRS the database lists under
    // several authorities with the same name is one CRS when the entries are the same CRS
    // (OGRSpatialReference::IsSame), and then the EPSG entry is the one returned (else the first);
    // entries that are different CRS make the name ambiguous: nothing.
    // The names are read from the database once, by the first call, with the PROJ search paths GDAL
    // uses; the call is thread safe. Nothing when the database cannot be read.
    std::optional<NamedCrs> projectedCrsNamed(const std::string &name);

    // The projected CRS that the end of `part` names: a text that was cut out of the bytes of a file may
    // begin with bytes that belong to the neighbouring data (")#NZGD2000 / New Zealand Transverse
    // Mercator 2000"), so the name is the longest end of `part` that begins at its start or right after a
    // character that is not a letter, a digit or '_' (which joins the words of a name of ESRI), and is the
    // name of a CRS. When that name is the name of several different CRS, nothing; a part that holds only a
    // piece of a name gives nothing.
    std::optional<NamedCrs> projectedCrsIn(const std::string &part);
} // namespace ddb::crsutil

#endif // CRS_NAMES_H
