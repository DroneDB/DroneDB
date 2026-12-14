/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

#include "test.h"
#include "mvt.h"

namespace
{

    using namespace ddb;
    // The heuristic is budget-based: targeting kMvtTileBudget MVT tiles for a
    // WGS84 envelope of `areaDeg2` square degrees, with the result clamped
    // to [kMvtMinZoomCap, kMvtMaxZoomCap]. featureCount is unused; it is
    // retained in the signature for ABI stability.

    TEST(testMvtDensity, TheMaximumZoomIsTheLargestWithinTheTileBudget)
    {
        struct Case
        {
            const char *name;
            long long featureCount;
            double areaDeg2;
            int zoom;
        };
        // An area of `a` square degrees has about a * 4^z / 64800 tiles at zoom z: the largest z with at
        // most 10000 of them is floor(log4(6.48e8 / a)), worked out here by hand
        const Case cases[] = {
            {"an empty layer", 0, 1.0, kMvtMaxZoomCap},
            {"one point", 1, 0.0, kMvtMaxZoomCap},
            {"above the cap: 21", 1000, 1e-4, kMvtMaxZoomCap},
            {"17.9", 1000, 0.01, 17},
            {"16.3", 1000, 0.1, 16},
            {"14.6", 1000, 1.0, 14},
            {"the same with other features: the tiles are the cost", 10000000, 1.0, 14},
            // A negative count is OGR's "unknown": the area decides, and no empty layer is assumed
            {"an unknown count", -1, 1.0, 14},
            {"11.3", 1000, 100.0, 11},
            {"9.7", 1000, 1000.0, 9},
            // The planet is not a supported use case (each tile clips every feature that overlaps it, and
            // the build takes hours): from a tenth of the globe, 6480 square degrees, the minimum
            {"just below a tenth of the globe: 8.3", 250, 6479.0, 8},
            {"a tenth of the globe", 100, kMvtGlobalCoverageThreshold * 360.0 * 180.0, kMvtMinZoomCap},
            {"the globe", 1, 360.0 * 180.0, kMvtMinZoomCap},
            {"the globe, unknown count", -1, 360.0 * 180.0, kMvtMinZoomCap},
            {"more than the globe", 250, 1e9, kMvtMinZoomCap},
        };
        for (const Case &c : cases)
            EXPECT_EQ(computeMvtMaxZoom(c.featureCount, c.areaDeg2), c.zoom) << c.name;
    }

} // namespace
