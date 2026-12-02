/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef PROCESS_SPAWN_H
#define PROCESS_SPAWN_H

// What process::run() and process::Session share and process_runner.h does not export: starting
// a child with exactly the standard streams it is given and nothing else,
// reaping and killing it, and collecting what it prints.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "fs.h"
#include "process_runner.h"
#include "unique_handle.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/types.h>
#endif

namespace ddb
{
    namespace process
    {
        namespace detail
        {

            using Clock = std::chrono::steady_clock;
            using std::chrono::milliseconds;

            // Size of a single read from a child pipe.
            constexpr size_t kReadChunk = 64 * 1024;

            // A line longer than this is delivered in pieces to onOutputLine.
            constexpr size_t kMaxLineLength = 64 * 1024;

            // Longest sleep between two looks at the child's exit while every monitored pipe is
            // closed: the cancellation and the limits are checked at least this often.
            constexpr long long kExitPollMs = 50;

            // Bounded buffer keeping only the most recent `capacity` bytes. Trimming
            // is amortised: the backing string may grow to 2x capacity before the
            // oldest bytes are dropped.
            class RingBuffer
            {
              public:
                explicit RingBuffer(size_t capacity) : capacity_(capacity > 0 ? capacity : 1) {}

                void append(const char *data, size_t n)
                {
                    if (n >= capacity_)
                    {
                        buf_.assign(data + (n - capacity_), capacity_);
                        return;
                    }
                    buf_.append(data, n);
                    if (buf_.size() > 2 * capacity_)
                        buf_.erase(0, buf_.size() - capacity_);
                }

                std::string str() const
                {
                    if (buf_.size() <= capacity_) return buf_;
                    return buf_.substr(buf_.size() - capacity_);
                }

              private:
                size_t capacity_;
                std::string buf_;
            };

            // Collects stdout/stderr: ring buffer, byte count and line callback.
            //
            // Without an omit predicate the ring holds the last bytes as they arrive. With one (a
            // line that must not be in the kept output, such as a progress line) the ring gets
            // each line only when it is complete, with the terminators it came with, except the
            // lines the predicate accepts; an unterminated last line is kept at finish. A line that
            // goes over kMaxLineLength is never judged: it is kept whole, as the pieces of it are
            // what the line callback gets. The byte count is that of everything read.
            //
            // When it is made from Options (the one-shot runs) an exception of a callback stops
            // further calls and is kept for the run to throw after the child has ended; the
            // session's stderr sink never throws: a logging callback must not abort its supervision.
            class OutputSink
            {
              public:
                using LineFunction = std::function<void(const std::string &)>;
                using LinePredicate = std::function<bool(const std::string &)>;

                OutputSink(size_t capacity, LineFunction onLine, LinePredicate omitLine = {}, bool keepCallbackError = false)
                    : ring_(capacity), onLine_(std::move(onLine)), omitLine_(std::move(omitLine)),
                      keepCallbackError_(keepCallbackError) {}

                explicit OutputSink(const Options &opts)
                    : OutputSink(opts.outputCapacity, opts.onOutputLine, opts.omitFromOutput, true) {}

                void feed(const char *data, size_t n)
                {
                    total_ += n;
                    if (!omitLine_) ring_.append(data, n);
                    if (!onLine_ && !omitLine_) return;
                    for (size_t i = 0; i < n; ++i)
                    {
                        const char c = data[i];
                        if (c == '\n' || c == '\r')
                        {
                            endLine(c);
                        }
                        else
                        {
                            partial_.push_back(c);
                            if (partial_.size() >= kMaxLineLength) cutLine();
                        }
                    }
                }

                // Delivers what is left of an unterminated line to the line callback
                void flush() { endLine(0); }

                void finish(Result &r)
                {
                    endLine(0);
                    r.outputTail = ring_.str();
                    r.totalBytes = total_;
                }

                // The most recent bytes fed (at most the capacity)
                std::string tail() const { return ring_.str(); }

                // A callback threw (only when made from Options)
                bool callbackFailed() const { return static_cast<bool>(error_); }

                // Throws what the callback threw, once
                void rethrowCallbackError()
                {
                    if (!error_) return;
                    std::exception_ptr error;
                    std::swap(error, error_);
                    std::rethrow_exception(error);
                }

              private:
                void remember()
                {
                    if (keepCallbackError_ && !error_) error_ = std::current_exception();
                }

                void deliver(const std::string &line)
                {
                    if (!onLine_ || error_) return;
                    try
                    {
                        onLine_(line);
                    }
                    catch (...)
                    {
                        remember();
                    }
                }

                bool omitted(const std::string &line)
                {
                    if (error_) return false;
                    try
                    {
                        return omitLine_(line);
                    }
                    catch (...)
                    {
                        remember();
                        return false;
                    }
                }

                // The line has reached the maximum length: its first piece goes on, and it is not
                // judged as a whole any more
                void cutLine()
                {
                    deliver(partial_);
                    if (omitLine_) ring_.append(partial_.data(), partial_.size());
                    partial_.clear();
                    cut_ = true;
                }

                // A terminator (or the end of the output: 0) ends the line being read
                void endLine(char terminator)
                {
                    const bool hasText = !partial_.empty();
                    if (hasText) deliver(partial_);
                    if (omitLine_)
                    {
                        if (!hasText && terminator == '\n' && swallowLf_)
                        {
                            // The line feed of a carriage return that ended a line left out
                            swallowLf_ = false;
                        }
                        else
                        {
                            const bool leaveOut = hasText && !cut_ && omitted(partial_);
                            swallowLf_ = leaveOut && terminator == '\r';
                            if (!leaveOut)
                            {
                                ring_.append(partial_.data(), partial_.size());
                                if (terminator != 0) ring_.append(&terminator, 1);
                            }
                        }
                    }
                    if (terminator != 0) cut_ = false;
                    partial_.clear();
                }

                RingBuffer ring_;
                LineFunction onLine_;
                LinePredicate omitLine_;
                bool keepCallbackError_;
                std::exception_ptr error_;
                std::string partial_;
                bool cut_ = false;        // the line being read went over kMaxLineLength
                bool swallowLf_ = false;  // the last line left out ended with a carriage return
                uint64_t total_ = 0;
            };

            // The binary and its arguments as one quoted command line
            std::string quotedCommandLine(const fs::path &binary, const std::vector<std::string> &args);

#ifndef _WIN32

            // pipe with FD_CLOEXEC on both ends (atomic where pipe2 exists); ends[0] is the
            // read end, ends[1] the write end.
            bool makePipe(UniqueFd (&ends)[2]);

            void killGroup(pid_t pid);

            // waitpid with EINTR retry. Returns false on unexpected failure.
            bool waitChild(pid_t pid, int &status);

            // Lets a waiter sleep until a child exits instead of polling for it. On Linux a pidfd
            // becomes readable when the child exits, so a poll() that includes fd() wakes at that
            // moment. Without one (another system, or a kernel without pidfd_open) fd() is -1
            // and slice() bounds each wait, starting at a millisecond and doubling up to
            // kExitPollMs, so a child about to exit is still noticed at once and one that runs
            // on costs a wake-up every kExitPollMs.
            class ExitWatch
            {
              public:
                // Starts watching `pid`, a child of this process that has not been reaped (its
                // pid cannot have been reused).
                void watch(pid_t pid);

                // The descriptor to poll for POLLIN, or -1.
                int fd() const { return pidfd_.get(); }

                // How long the next wait may last, given the caller's own bound `ms`: `ms` with
                // a pidfd, the current fallback interval (at most `ms`) without.
                long long slice(long long ms);

              private:
                UniqueFd pidfd_;
                long long fallbackMs_ = 1;
            };

            // The parent's environment with the overrides applied (the parent's own is never
            // modified).
            std::vector<std::string> childEnvironment(const std::vector<std::pair<std::string, std::string>> &overrides);

            // "<what>: <strerror(errno)>"
            std::string errnoMessage(const char *what);

            // What the child gets: the three standard streams (the same descriptor may serve
            // stdout and stderr), and nothing else.
            struct SpawnRequest
            {
                const std::string &path;
                std::vector<std::string> &argv; // argv[0] included
                std::vector<std::string> &env;
                int stdinFd;
                int stdoutFd;
                int stderrFd;
                // Linux: SIGKILL the child when the spawning thread exits (one-shot runs, which
                // are supervised by that thread). Long-lived children must not use it: hosts
                // spawn from pool threads that come and go.
                bool dieWithThread;
                // RLIMIT_AS of the child in bytes; 0: unchanged
                std::uint64_t maxMemoryBytes;
            };

            // fork() + execve() of the request, then the exec status: the pid, or -1 with `error`
            // saying what failed (the child, if forked, is reaped). The caller's copies of the
            // child's descriptors are left open for the caller to close. Everything the child
            // touches is prepared before fork(), so this is safe from a multi-threaded host.
            pid_t spawnChild(const SpawnRequest &req, std::string &error);

#else

            std::string winErrorMessage(DWORD err);

            // What the child gets: the three standard handles and exactly the inheritable handles
            // listed (the standard ones included), nothing else.
            struct WinSpawnRequest
            {
                const fs::path &binary;
                const std::string &commandLine; // quoted as the child must parse it
                const std::vector<std::pair<std::string, std::string>> &envOverrides;
                HANDLE stdIn;
                HANDLE stdOut;
                HANDLE stdErr;
                std::vector<HANDLE> inherit;
                // Per-process memory limit of the child's job in bytes; 0: none
                std::uint64_t maxMemoryBytes;
            };

            // A started child: the process and the kill-on-close job it runs in.
            struct WinChild
            {
                UniqueHandle process;
                UniqueHandle job;
                bool inJob = false;

                void terminate()
                {
                    if (inJob)
                        TerminateJobObject(job.get(), 1);
                    else
                        TerminateProcess(process.get(), 1);
                }
            };

            // Creates the child suspended, puts it in a kill-on-close job and lets it run. False:
            // `error` says what failed. The caller's copies of the child's handles stay open for
            // the caller to close.
            bool spawnChild(const WinSpawnRequest &req, WinChild &child, std::string &error);

#endif

        } // namespace detail
    } // namespace process
} // namespace ddb

#endif // PROCESS_SPAWN_H
