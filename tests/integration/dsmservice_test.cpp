/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

#include "gtest/gtest.h"
#include "dsmservice.h"

namespace
{

    TEST(dsmServiceAltitude, Normal)
    {
        // brighton beach
        const float altitude = DSMService::get()->getAltitude(46.84260708333, -91.99455988889);
        if (altitude == 0)
            GTEST_SKIP() << "No elevation: the DSM service is down, or has no API key (DDB_OPENTOPOGRAPHY_KEY)";
        EXPECT_NEAR(altitude, 191, 2);
    }

}
