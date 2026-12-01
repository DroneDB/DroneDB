/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

#include <iostream>
#include "include/move.h"

#include "dataset_move.h"
#include "dbops.h"

namespace cmd
{

    void Move::setOptions(cxxopts::Options &opts)
    {
        // clang-format off
    opts
    .positional_help("[args] SOURCE DEST")
    .custom_help("move image1.JPG photos/image1.JPG");
    cmd::addWorkingDirOption(opts);
    opts.add_options()
    ("s,source", "The file or folder to move", cxxopts::value<std::string>())
    ("d,dest", "Where to move it to (an existing folder takes it in)", cxxopts::value<std::string>());
        // clang-format on
        // Two paths, not a list: a list would be split at the commas of a name
        opts.parse_positional({"source", "dest"});
    }

    std::string Move::description()
    {
        return "Move or rename a file or directory of a dataset, on the disk and in the index. The metadata of the entries moves with them";
    }

    int Move::run(cxxopts::ParseResult &opts)
    {
        if (opts.count("source") != 1 || opts.count("dest") != 1 || !opts.unmatched().empty())
        {
            usageError();
        }

        const auto ddbPath = opts["working-dir"].as<std::string>();
        const auto source = opts["source"].as<std::string>();
        const auto dest = opts["dest"].as<std::string>();

        const auto db = ddb::open(std::string(ddbPath), true);

        // One line for each entry that moved: the folders and the nested files of a folder as well
        for (const auto &entry : ddb::moveIndexedPath(db.get(), source, dest))
            std::cout << "R\t" << entry.from << "\t" << entry.to << std::endl;
        return EXIT_SUCCESS;
    }

}
