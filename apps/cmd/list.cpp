/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

#include <iostream>
#include <fstream>
#include "include/list.h"

#include <ddb.h>

#include "fs.h"
#include "dbops.h"

#include "exceptions.h"
#include "basicgeometry.h"
#include "mio.h"

namespace cmd
{

	void List::setOptions(cxxopts::Options &opts)
	{
		// clang-format off
		opts
			.positional_help("[args]")
			.custom_help("list *.JPG")
			.add_options()
			("i,input", "File(s) to list", cxxopts::value<std::vector<std::string>>());
		cmd::addOutputOption(opts, "Output file to write results to", "stdout");
		cmd::addWorkingDirOption(opts);
		cmd::addFormatOption(opts);
		// clang-format on
		opts.parse_positional({"input"});
	}

	std::string List::description()
	{
		return "List indexed files and directories";
	}

	int List::run(cxxopts::ParseResult &opts)
	{

		const auto ddbPath = opts["working-dir"].as<std::string>();
		const auto paths = opts.count("input") > 0 ? opts["input"].as<std::vector<std::string>>() : std::vector<std::string>();
		const auto format = cmd::getFormatOption(opts);

		// Always recursive: users can scope output via the input paths/patterns.
		const bool recursive = true;
		const int maxRecursionDepth = 0;

		const auto db = ddb::open(std::string(ddbPath), true);

		if (opts.count("output"))
		{
			const std::string filename = opts["output"].as<std::string>();
			std::ofstream file(ddb::io::fromUtf8(filename), std::ios::out | std::ios::trunc | std::ios::binary);
			if (!file.is_open())
				throw ddb::FSException("Cannot open " + filename);

			listIndexWithNested(db.get(), paths, file, format, recursive, maxRecursionDepth);

			file.close();
		}
		else
		{
			listIndexWithNested(db.get(), paths, std::cout, format, recursive, maxRecursionDepth);
		}

	    return EXIT_SUCCESS;
	}

}
