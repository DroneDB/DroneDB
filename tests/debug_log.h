/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef DEBUG_LOG_H
#define DEBUG_LOG_H

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "ddb.h"
#include "logger.h"

namespace testtools
{
    // The debug records of libddb while in scope, through the host's log callback
    class DebugLog {
    public:
        DebugLog() : previous_(plog::get()->getMaxSeverity()) {
            plog::get()->setMaxSeverity(plog::debug);
            DDBSetLogCallback(&DebugLog::collect, DDB_LOG_DEBUG, this);
        }
        ~DebugLog() {
            DDBSetLogCallback(nullptr, DDB_LOG_TRACE, nullptr);
            plog::get()->setMaxSeverity(previous_);
        }
        DebugLog(const DebugLog &) = delete;
        DebugLog &operator=(const DebugLog &) = delete;

        bool has(const std::string &text) { return !matching(text).empty(); }

        // The records that contain `text`
        std::vector<std::string> matching(const std::string &text) {
            const std::lock_guard lock(mutex_);
            std::vector<std::string> out;
            for (const auto &m : messages_)
                if (m.find(text) != std::string::npos)
                    out.push_back(m);
            return out;
        }

    private:
        static void collect(int, const char *message, const char *, uint64_t, void *self) {
            auto *log = static_cast<DebugLog *>(self);
            const std::lock_guard lock(log->mutex_);
            log->messages_.emplace_back(message);
        }

        plog::Severity previous_;
        std::mutex mutex_;
        std::vector<std::string> messages_;
    };

} // namespace testtools

#endif // DEBUG_LOG_H
