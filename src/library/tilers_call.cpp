/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

#include "tilers_call.h"

#include <string>
#include <utility>

#include "cancellation.h"
#include "exceptions.h"
#include "logger.h"

namespace ddb::tilers
{
    void check(ddbtErr rc)
    {
        if (rc == DDBT_ERR_NONE)
            return;
        const std::string message = ddbtLastError();
        switch (rc)
        {
        case DDBT_ERR_INVALIDARGS:
            throw InvalidArgsException(message);
        case DDBT_ERR_REFUSED:
            throw RefusedArgumentException(message);
        case DDBT_ERR_TOO_LARGE:
            throw OutputTooLargeException(message);
        case DDBT_ERR_NOTFOUND:
            throw FSException(message);
        case DDBT_ERR_CANCELED:
            throw CanceledException(message);
        default:
            throw GDALException(message);
        }
    }

    void throwIfNoSpace(ddbtErr rc, const std::string &what)
    {
        if (rc == DDBT_ERR_NO_SPACE)
            throw RetryableBuildException(what + " ran out of space: " + std::string(ddbtLastError()),
                                          RetryableBuildReason::NoSpaceOnDevice);
    }

    void checkBuild(ddbtErr rc, const std::string &what,
                    const std::function<void(const std::string &)> &throwUnbuildable)
    {
        throwIfNoSpace(rc, what);
        cancel::throwIfCanceled();
        if (rc == DDBT_ERR_INVALIDARGS || rc == DDBT_ERR_NOT_IMPLEMENTED)
            throwUnbuildable(ddbtLastError());
        check(rc);
    }

    KeepGoing::KeepGoing(std::function<void(double)> observer)
        : token_(cancel::threadToken()), observer_(std::move(observer))
    {
    }

    int KeepGoing::forward(double fraction, void *self)
    {
        auto *keepGoing = static_cast<KeepGoing *>(self);
        if (cancel::isCanceled(keepGoing->token_.get()))
            return 1;
        if (!keepGoing->observer_)
            return 0;
        try
        {
            keepGoing->observer_(fraction);
        }
        catch (...)
        {
            keepGoing->failure_ = std::current_exception();
            return 1;
        }
        // The observer may have asked to stop (a progress callback of the host cancels the token)
        return cancel::isCanceled(keepGoing->token_.get()) ? 1 : 0;
    }

    void KeepGoing::finish(ddbtErr rc) const
    {
        if (failure_)
            std::rethrow_exception(failure_);
        if (rc == DDBT_ERR_CANCELED)
            cancel::throwIfCanceled();
    }

    BuildProgress::BuildProgress(std::string label, std::function<void(double)> report)
        : label_(std::move(label)), report_(std::move(report))
    {
    }

    void BuildProgress::forward(double fraction, const char *, void *self)
    {
        static_cast<BuildProgress *>(self)->onProgress(fraction);
    }

    void BuildProgress::onProgress(double fraction)
    {
        const int pct = static_cast<int>(fraction * 100.0);
        int prev = lastPct_.load();
        if (pct < prev + 1 || !lastPct_.compare_exchange_strong(prev, pct))
            return;
        if (report_)
            report_(fraction);
        if (pct / 5 != prev / 5)
        {
            LOGD << label_ << " progress: " << pct << "%";
        }
    }
} // namespace ddb::tilers
