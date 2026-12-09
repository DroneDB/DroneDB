/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

#ifndef LOGGER_H
#define LOGGER_H

#include <string_view>

#include <plog/Log.h>
#include <plog/Init.h>
#include <plog/Initializers/RollingFileInitializer.h>
#include <plog/Appenders/ConsoleAppender.h>
#include <plog/Formatters/TxtFormatter.h>
#include <plog/Formatters/CsvFormatter.h>
#include <plog/Formatters/MessageOnlyFormatter.h>


namespace ddb::logging {

// Starts the logger (once per process): the console, or the host's log callback, and with
// logToFile also the rolling file ddb-log.csv
void init(bool logToFile = false);
void setVerbose();
// Writes out what the log appenders buffered (stdout, stderr): before the host exits (DDBShutdown)
void flush();

// Whether the process meets the notice `name` for the first time: a notice about the configuration of the
// process (an optional key that is not set) is logged once in its life, not by every request that meets it:
//   if (logging::firstTimeInProcess("dsm-key")) LOGW << "...";
// Thread-safe: of calls at the same time with one name, one is the first.
bool firstTimeInProcess(std::string_view name);
// Whether the process met the notice `name` already (firstTimeInProcess)
bool metInProcess(std::string_view name);

}  // namespace ddb::logging

#endif // LOGGER_H
