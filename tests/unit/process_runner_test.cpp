/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// Shared lifecycle tests use a portable child; shell/descriptor tests remain
// platform-specific, and tests that inspect /proc are Linux-only.

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "fs.h"
#include "gtest/gtest.h"
#include "mio.h"
#include "process_runner.h"
#include "sanitizer_hooks.h"
#include "test.h"
#include "testarea.h"
#include "utils.h"
#include "helpers/process_test_utils.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {

using namespace ddb;
using std::chrono::milliseconds;

// The limit of a child that must end by itself, and how long a run that must be stopped (a
// timeout, a drain deadline, a kill) may take before the test calls it unstopped
constexpr milliseconds kControlLimit{30000};
// How long a child lives that a run must stop: far beyond kControlLimit, so a run that ends within
// kControlLimit was stopped and did not wait for the child, however loaded the machine is
constexpr milliseconds kStoppedChildLife = 4 * kControlLimit;
const std::string kStoppedChildLifeMs = std::to_string(kStoppedChildLife.count());

#ifdef _WIN32
#define SKIP_ON_WINDOWS() GTEST_SKIP() << "process runner tests drive /bin/sh (POSIX only)"
#else
#define SKIP_ON_WINDOWS() \
    do {                  \
    } while (0)
#endif

#ifdef __linux__
#define SKIP_WITHOUT_PROC() \
    do {                    \
    } while (0)
#else
#define SKIP_WITHOUT_PROC() GTEST_SKIP() << "needs Linux /proc"
#endif

const fs::path kSh = "/bin/sh";

process::Result sh(const std::string& script, process::Options opts = process::Options()) {
    return process::run(kSh, {"-c", script, "sh"}, opts);
}

std::string readText(const fs::path& p) {
    std::ifstream in(p.string(), std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

std::vector<std::string> splitLines(const std::string& s) {
    std::vector<std::string> out;
    std::istringstream in(s);
    std::string l;
    while (std::getline(in, l))
        if (!l.empty()) out.push_back(l);
    return out;
}

// True when pid no longer exists or is a zombie (dead but not yet reaped by its
// new parent). Waits up to `within`.
bool processGone(unsigned long pid, milliseconds within) {
    const auto deadline = std::chrono::steady_clock::now() + within;
    for (;;) {
        bool gone = false;
#ifdef _WIN32
        HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
        if (process) {
            gone = WaitForSingleObject(process, 0) == WAIT_OBJECT_0;
            CloseHandle(process);
        } else {
            gone = GetLastError() == ERROR_INVALID_PARAMETER;
        }
#else
        if (::kill(pid, 0) != 0 && errno == ESRCH) {
            gone = true;
        } else {
#ifdef __linux__
            const std::string stat = readText("/proc/" + std::to_string(pid) + "/stat");
            const auto rp = stat.rfind(')');
            gone = stat.empty() || (rp != std::string::npos && rp + 2 < stat.size() &&
                                    (stat[rp + 2] == 'Z' || stat[rp + 2] == 'X'));
#endif
        }
#endif
        if (gone) return true;
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(milliseconds(20));
    }
}

bool waitForFile(const fs::path& p, milliseconds within) {
    const auto deadline = std::chrono::steady_clock::now() + within;
    while (std::chrono::steady_clock::now() < deadline) {
        if (fs::exists(p) && !readText(p).empty()) return true;
        std::this_thread::sleep_for(milliseconds(20));
    }
    return false;
}

TEST(processRunner, exitCodePropagated) {
    const auto r = process::run(testChildPath(), {"exit", "7"});
    EXPECT_TRUE(r.started);
    EXPECT_TRUE(r.exited);
    EXPECT_EQ(r.exitCode, 7);
    EXPECT_EQ(r.termSignal, 0);
    EXPECT_FALSE(r.timedOut);
    EXPECT_FALSE(r.descendantsTerminated);
    EXPECT_FALSE(r.success());
    EXPECT_EQ(r.outputTail, "hello\n");
    EXPECT_EQ(r.totalBytes, 6u);
    EXPECT_NE(r.describe().find("exited with code 7"), std::string::npos) << r.describe();

    const auto ok = process::run(testChildPath(), {"exit", "0"});
    EXPECT_TRUE(ok.success());
}

// The output pipe reaches EOF a moment before the exiting child can be reaped: run() must then
// wake on the exit itself, not on the next tick of a coarse poll that would add tens of
// milliseconds to every short tool call. The median keeps a loaded machine from failing it.
// Sanitizer builds skip it: there the start of the instrumented child alone takes ~30 ms. So
// does Windows, where run() waits on the process handle and creating a process alone takes
// about 50 ms.
TEST(processRunner, shortChildReturnsPromptly) {
    SKIP_ON_WINDOWS();
    if (std::getenv("DDB_SKIP_TIMING_TESTS") != nullptr)
        GTEST_SKIP() << "timing test disabled";
    constexpr int kRuns = 50;
    std::vector<double> ms;
    ms.reserve(kRuns);
    for (int i = 0; i < kRuns; ++i) {
        const auto start = std::chrono::steady_clock::now();
        const auto r = process::run(testChildPath(), {"exit", "0"});
        ms.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
        ASSERT_TRUE(r.success()) << r.describe();
    }
    std::sort(ms.begin(), ms.end());
    const double median = ms[kRuns / 2];
    std::cout << "process::run of a short child: median " << median << " ms, min " << ms.front()
              << " ms, max " << ms.back() << " ms over " << kRuns << " runs" << std::endl;
    EXPECT_LT(median, 25.0);
}

TEST(processRunner, stdoutAndStderrMerged) {
    SKIP_ON_WINDOWS();
    std::vector<std::string> lines;
    process::Options opts;
    opts.onOutputLine = [&lines](const std::string& l) { lines.push_back(l); };
    const auto r = sh("echo out; echo err >&2; printf 'cr\\rlast'", opts);
    ASSERT_TRUE(r.success()) << r.describe();
    EXPECT_EQ(lines, (std::vector<std::string>{"out", "err", "cr", "last"}));
}

TEST(processRunner, signalNumberReported) {
    SKIP_ON_WINDOWS();
    const auto r = sh("kill -TERM $$; sleep 5");
    EXPECT_TRUE(r.started);
    EXPECT_FALSE(r.exited);
    EXPECT_FALSE(r.timedOut);
#ifndef _WIN32
    EXPECT_EQ(r.termSignal, SIGTERM);
#endif
    EXPECT_NE(r.describe().find("signal 15"), std::string::npos) << r.describe();
}

TEST(processRunner, stdinIsNullDevice) {
    SKIP_ON_WINDOWS();
    process::Options opts;
    opts.idleTimeout = kStoppedChildLife;
    const auto start = std::chrono::steady_clock::now();
    // cat gets EOF immediately: it must not wait on the parent's stdin.
    const auto r = sh("cat; echo done", opts);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    ASSERT_TRUE(r.success()) << r.describe();
    EXPECT_EQ(r.outputTail, "done\n");
    EXPECT_LT(elapsed, kControlLimit);

#ifdef __linux__
    const auto link = sh("readlink /proc/self/fd/0");
    ASSERT_TRUE(link.success());
    EXPECT_EQ(link.outputTail, "/dev/null\n");
#endif
}

TEST(processRunner, onlyStandardFdsInherited) {
    SKIP_ON_WINDOWS();
    SKIP_WITHOUT_PROC();
#ifndef _WIN32
    // A descriptor the parent holds WITHOUT close-on-exec, at a high number.
    const int raw = ::open("/dev/null", O_RDONLY);
    ASSERT_GE(raw, 0);
    const int leaked = ::fcntl(raw, F_DUPFD, 57);
    ::close(raw);
    ASSERT_GE(leaked, 57);

    // `ls` lists the shell's descriptor table (its own directory fd is not in it).
    const std::string listFds = "ls /proc/$$/fd";

    const auto r = sh(listFds);
    ASSERT_TRUE(r.success()) << r.describe() << " " << r.outputTail;
    std::set<int> fds;
    for (const auto& l : splitLines(r.outputTail)) fds.insert(std::stoi(l));
    EXPECT_EQ(fds, (std::set<int>{0, 1, 2})) << r.outputTail;

    ::close(leaked);
#endif
}

TEST(processRunner, idleTimeoutKillsProcessGroup) {
    TestArea ta(TEST_NAME);
    const fs::path pidFile = ta.getPath("grandchild.pid");
    io::assureIsRemoved(pidFile);

    process::Options opts;
    opts.idleTimeout = milliseconds(800);
    const auto start = std::chrono::steady_clock::now();
    const auto r = process::run(testChildPath(), {"descendant", pidFile.string(), "silent", kStoppedChildLifeMs, "0"}, opts);
    const auto elapsed = std::chrono::steady_clock::now() - start;

    EXPECT_TRUE(r.started);
    EXPECT_TRUE(r.timedOut);
    EXPECT_FALSE(r.success());
#ifndef _WIN32
    EXPECT_EQ(r.termSignal, SIGKILL);
#endif
    EXPECT_FALSE(r.descendantsTerminated);
    EXPECT_NE(r.describe().find("without output"), std::string::npos) << r.describe();
    EXPECT_LT(elapsed, kControlLimit);

    ASSERT_TRUE(waitForFile(pidFile, milliseconds(2000)));
    const auto grandchild = std::stoul(readText(pidFile));
    ASSERT_GT(grandchild, 0);
    // The grandchild runs until it is killed
    EXPECT_TRUE(processGone(grandchild, kControlLimit)) << "grandchild " << grandchild << " survived";
}

// A child that closes every monitored pipe but keeps running is still
// subject to the idle timeout (measured from its last output).
TEST(processRunner, idleTimeoutAppliesAfterPipesClosed) {
    process::Options opts;
    opts.idleTimeout = milliseconds(800);
    const auto start = std::chrono::steady_clock::now();
    const auto r = process::run(testChildPath(), {"close-output", kStoppedChildLifeMs, "0"}, opts);
    const auto elapsed = std::chrono::steady_clock::now() - start;

    EXPECT_TRUE(r.started);
    EXPECT_TRUE(r.timedOut) << r.describe();
    EXPECT_FALSE(r.success());
#ifndef _WIN32
    EXPECT_EQ(r.termSignal, SIGKILL);
#endif
    EXPECT_NE(r.outputTail.find("before-close"), std::string::npos);
    EXPECT_GE(elapsed, milliseconds(700));
    EXPECT_LT(elapsed, kControlLimit);

    // Control: closing the pipes and exiting before the deadline is a normal exit. The limit is
    // far above the time a busy machine takes to start a process.
    opts.idleTimeout = kControlLimit;
    const auto quick = process::run(testChildPath(), {"close-output", "200", "4"}, opts);
    EXPECT_FALSE(quick.timedOut) << quick.describe();
    EXPECT_TRUE(quick.exited);
    EXPECT_EQ(quick.exitCode, 4);
}

// A child that never stops writing never trips the idle timeout; maxRuntime
// still bounds it (dwg2dxf can loop while printing warnings).
TEST(processRunner, maxRuntimeKillsChattyChild) {
    process::Options opts;
    opts.idleTimeout = milliseconds(800);
    opts.maxRuntime = milliseconds(1500);
    const auto start = std::chrono::steady_clock::now();
    const auto r = process::run(testChildPath(), {"descendant-worker", "streaming"}, opts);
    const auto elapsed = std::chrono::steady_clock::now() - start;

    EXPECT_TRUE(r.started);
    EXPECT_TRUE(r.timedOut) << r.describe();
    EXPECT_FALSE(r.success());
    EXPECT_GT(r.totalBytes, 0u);
    EXPECT_NE(r.describe().find("time limit"), std::string::npos) << r.describe();
    EXPECT_GE(elapsed, milliseconds(1400));
    // The worker streams until it is killed
    EXPECT_LT(elapsed, kControlLimit);
}

// maxRuntime also applies after the child closed its pipes, with the idle
// timeout disabled.
TEST(processRunner, maxRuntimeAppliesAfterPipesClosed) {
    process::Options opts;
    opts.idleTimeout = milliseconds(0);
    opts.maxRuntime = milliseconds(800);
    const auto r = process::run(testChildPath(), {"close-output", kStoppedChildLifeMs, "0"}, opts);

    EXPECT_TRUE(r.timedOut) << r.describe();
    EXPECT_NE(r.describe().find("time limit"), std::string::npos) << r.describe();
    EXPECT_LT(r.duration, kControlLimit);

    // Control: a quick child finishes normally under a limit. The limit is far above the time a
    // busy machine takes to start a process.
    opts.maxRuntime = kControlLimit;
    const auto quick = process::run(testChildPath(), {"exit", "0"}, opts);
    EXPECT_TRUE(quick.success()) << quick.describe();
}

TEST(processRunner, ringBufferKeepsTail) {
    SKIP_ON_WINDOWS();
    size_t lineCount = 0;
    process::Options opts;
    opts.outputCapacity = 100;
    opts.onOutputLine = [&lineCount](const std::string&) { ++lineCount; };
    const auto r = sh("i=1; while [ $i -le 3000 ]; do echo $i; i=$((i+1)); done", opts);
    ASSERT_TRUE(r.success()) << r.describe();

    std::string expected;
    for (int i = 1; i <= 3000; ++i) expected += std::to_string(i) + "\n";
    EXPECT_EQ(r.totalBytes, expected.size());
    EXPECT_EQ(r.outputTail, expected.substr(expected.size() - 100));
    EXPECT_EQ(lineCount, 3000u);
    EXPECT_EQ(r.tail(10), "..." + expected.substr(expected.size() - 10));
}

// ------------------------------------------------------------------------ lines left out of the tail

// The child writes `chunks` (escapes: \\n, \\r, \\\\), one write each `pause` apart, and ends with
// `exitCode`
process::Result writeChunks(const std::vector<std::string>& chunks, process::Options opts, int exitCode = 0,
                            milliseconds pause = milliseconds(20)) {
    std::vector<std::string> args = {"write-chunks", std::to_string(pause.count()), std::to_string(exitCode)};
    args.insert(args.end(), chunks.begin(), chunks.end());
    return process::run(testChildPath(), args, opts);
}

bool startsWithProg(const std::string& line) { return line.rfind("prog", 0) == 0; }

// A line the predicate accepts leaves the kept output with its terminator, whatever the chunks that
// carry it end on (inside a line, between a carriage return and its line feed); every other line is kept
// as the child wrote it, terminators included; the line callback and the byte count see everything
TEST(processRunner, aLineThatIsOmittedLeavesTheTailWithItsTerminator) {
    std::vector<std::string> lines;
    process::Options opts;
    opts.onOutputLine = [&lines](const std::string& l) { lines.push_back(l); };
    opts.omitFromOutput = startsWithProg;
    const auto r = writeChunks({"prog 1\\nke", "ep\\npr", "og 2\\r", "\\nkeep2\\r\\nprog 3\\r", "keep3\\rprog 4\\n\\nprog 5"}, opts);
    ASSERT_TRUE(r.success()) << r.describe();

    EXPECT_EQ(r.outputTail, "keep\nkeep2\r\nkeep3\r\n");
    EXPECT_EQ(lines,
              (std::vector<std::string>{"prog 1", "keep", "prog 2", "keep2", "prog 3", "keep3", "prog 4", "prog 5"}));
    EXPECT_EQ(r.totalBytes, std::string("prog 1\nkeep\nprog 2\r\nkeep2\r\nprog 3\rkeep3\rprog 4\n\nprog 5").size());
}

TEST(processRunner, anUnterminatedLastLineIsKeptUnlessItIsOmitted) {
    process::Options opts;
    opts.omitFromOutput = startsWithProg;
    EXPECT_EQ(writeChunks({"prog 1\\nthe reason: it ", "failed"}, opts).outputTail, "the reason: it failed");
    EXPECT_EQ(writeChunks({"the reason\\nprog 2"}, opts).outputTail, "the reason\n");
    EXPECT_EQ(writeChunks({"prog 1\\r"}, opts).outputTail, "");
}

// Without the predicate, the tail is the bytes as they came
TEST(processRunner, withoutAPredicateTheTailIsTheBytesAsTheyCame) {
    process::Options opts;
    const auto r = writeChunks({"prog 1\\r", "\\nkeep\\r\\n\\nprog 2"}, opts);
    EXPECT_EQ(r.outputTail, "prog 1\r\nkeep\r\n\nprog 2");
    EXPECT_EQ(r.totalBytes, r.outputTail.size());
}

// A line longer than the maximum of a line (it reaches the callback in pieces) is not judged, so what
// continues it is kept too, and so is a short line that follows
TEST(processRunner, aLineLongerThanTheMaximumIsKeptWhole) {
    process::Options opts;
    opts.outputCapacity = 1 << 20;
    std::vector<std::string> lines;
    opts.onOutputLine = [&lines](const std::string& l) { lines.push_back(l); };
    opts.omitFromOutput = [](const std::string& line) { return !line.empty() && line.front() == 'x'; };
    const auto r = process::run(testChildPath(), {"long-line", "70000"}, opts);
    ASSERT_TRUE(r.success()) << r.describe();
    EXPECT_EQ(r.outputTail, std::string(70000, 'x') + "\n");
    EXPECT_GE(lines.size(), 2u);
    EXPECT_EQ(r.totalBytes, 70001u);

    // The next line is judged as any other
    const auto next = writeChunks({"y\\n", "xx\\n", "z\\n"}, opts);
    EXPECT_EQ(next.outputTail, "y\nz\n");
}

TEST(processRunner, theTailKeepsItsLimitWhenLinesAreOmitted) {
    process::Options opts;
    opts.outputCapacity = 10;
    opts.omitFromOutput = startsWithProg;
    const auto r = writeChunks({"0123456789\\nprog\\nabcdefghij\\nprog\\nklm\\n"}, opts);
    EXPECT_EQ(r.outputTail, "fghij\nklm\n");
}

// What a line callback throws stops the child at once and is thrown by run() after it has ended; the
// same for the predicate and for a line that is not terminated
TEST(processRunner, anExceptionOfALineCallbackStopsTheChildAndIsThrown) {
    struct Stop : std::runtime_error {
        Stop() : std::runtime_error("stop") {}
    };
    // Lines that take the child kStoppedChildLife to write, unless it is stopped
    constexpr int kLines = 100;
    const std::vector<std::string> many(kLines, "line\\n");
    const milliseconds pause = kStoppedChildLife / kLines;
    const auto start = std::chrono::steady_clock::now();
    int calls = 0;
    {
        process::Options opts;
        opts.onOutputLine = [&calls](const std::string&) {
            ++calls;
            throw Stop();
        };
        EXPECT_THROW(writeChunks(many, opts, 0, pause), Stop);
        EXPECT_EQ(calls, 1) << "the callback is not called again after it threw";
    }
    {
        process::Options opts;
        opts.omitFromOutput = [](const std::string&) -> bool { throw Stop(); };
        EXPECT_THROW(writeChunks(many, opts, 0, pause), Stop);
    }
    {
        process::Options opts;
        opts.onOutputLine = [](const std::string&) { throw Stop(); };
        EXPECT_THROW(writeChunks({"no terminator"}, opts), Stop);
    }
    // A child that was not stopped would take kStoppedChildLife, each time
    EXPECT_LT(std::chrono::steady_clock::now() - start, kControlLimit);
}

TEST(processRunner, envOverrideReplacesInheritedValue) {
    SKIP_ON_WINDOWS();
#ifndef _WIN32
    setEnv("DDB_PR_TEST_A", "inherited");
    setEnv("DDB_PR_TEST_B", "kept");
    unsetEnv("DDB_PR_TEST_C");

    process::Options opts;
    opts.envOverrides = {{"DDB_PR_TEST_A", "override"}, {"DDB_PR_TEST_C", "added"}};
    const auto r = sh("env | grep '^DDB_PR_TEST_' | sort", opts);

    // The parent's own environment is untouched.
    EXPECT_STREQ(std::getenv("DDB_PR_TEST_A"), "inherited");
    EXPECT_EQ(std::getenv("DDB_PR_TEST_C"), nullptr);

    unsetEnv("DDB_PR_TEST_A");
    unsetEnv("DDB_PR_TEST_B");

    ASSERT_TRUE(r.success()) << r.describe();
    EXPECT_EQ(splitLines(r.outputTail),
              (std::vector<std::string>{"DDB_PR_TEST_A=override", "DDB_PR_TEST_B=kept", "DDB_PR_TEST_C=added"}));

    // Without overrides the environment is inherited unchanged.
    setEnv("DDB_PR_TEST_A", "plain");
    const auto r2 = sh("printf '%s' \"$DDB_PR_TEST_A\"");
    unsetEnv("DDB_PR_TEST_A");
    EXPECT_EQ(r2.outputTail, "plain");
#endif
}

TEST(processRunner, execFailureReported) {
    SKIP_ON_WINDOWS();
    const auto missing = process::run("/nonexistent/ddb_missing_tool", {"--help"});
    EXPECT_FALSE(missing.started);
    EXPECT_FALSE(missing.success());
    EXPECT_NE(missing.describe().find("failed to start"), std::string::npos) << missing.describe();
    EXPECT_NE(missing.describe().find("No such file"), std::string::npos) << missing.describe();

    TestArea ta(TEST_NAME);
    const fs::path notExec = ta.getPath("not_executable.sh");
    {
        std::ofstream o(notExec.string());
        o << "#!/bin/sh\necho hi\n";
    }
    fs::permissions(notExec, fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::replace);
    const auto denied = process::run(notExec, {});
    EXPECT_FALSE(denied.started);
    EXPECT_NE(denied.describe().find("Permission denied"), std::string::npos) << denied.describe();
}

// The parent's pipe ends and /dev/null are owned by UniqueFd, so every exit path of
// run() (success, exec failure, timeout kill) closes all of them.
TEST(processRunner, parentDescriptorsClosedOnEveryPath) {
    SKIP_ON_WINDOWS();
    SKIP_WITHOUT_PROC();
    const auto openDescriptors = [] {
        return std::distance(fs::directory_iterator("/proc/self/fd"), fs::directory_iterator());
    };
    const auto before = openDescriptors();

    EXPECT_TRUE(sh("echo out").success());

    EXPECT_FALSE(process::run("/nonexistent/ddb_missing_tool", {}).started);

    process::Options idle;
    idle.idleTimeout = milliseconds(200);
    EXPECT_TRUE(sh("exec sleep 30", idle).timedOut);

    EXPECT_EQ(openDescriptors(), before);
}

TEST(processRunner, scriptWithShebangRuns) {
    SKIP_ON_WINDOWS();
    TestArea ta(TEST_NAME);
    const fs::path script = ta.getPath("script.sh");
    {
        std::ofstream o(script.string());
        o << "#!/bin/sh\necho \"args:$#:$1:$2\"\nexit 3\n";
    }
    fs::permissions(script, fs::perms::owner_all, fs::perm_options::replace);
    const auto r = process::run(script, {"a b", "c"});
    ASSERT_TRUE(r.started) << r.describe();
    EXPECT_EQ(r.exitCode, 3);
    EXPECT_EQ(r.outputTail, "args:2:a b:c\n");
}

// The direct child exits but a background descendant keeps the output pipe open:
// run() returns after the drain grace period and kills the straggler.
TEST(processRunner, strayDescendantDoesNotBlock) {
    TestArea ta(TEST_NAME);
    const fs::path pidFile = ta.getPath("stray.pid");
    io::assureIsRemoved(pidFile);

    const auto start = std::chrono::steady_clock::now();
    const auto r = process::run(testChildPath(), {"descendant", pidFile.string(), "silent", "0", "4"});
    const auto elapsed = std::chrono::steady_clock::now() - start;

    EXPECT_TRUE(r.exited);
    EXPECT_EQ(r.exitCode, 4);
    EXPECT_FALSE(r.timedOut);
    EXPECT_TRUE(r.descendantsTerminated);
    EXPECT_NE(r.describe().find("stray descendants terminated"), std::string::npos) << r.describe();
    // The descendant runs until it is killed: a run that ends within the limit did not wait for it
    EXPECT_LT(elapsed, process::kExitDrainGrace + kControlLimit);

    ASSERT_TRUE(waitForFile(pidFile, milliseconds(2000)));
    const auto stray = std::stoul(readText(pidFile));
    EXPECT_TRUE(processGone(stray, kControlLimit)) << "descendant " << stray << " survived";
}

class ProcessRunnerDescendant : public ::testing::TestWithParam<std::string> {};

// Activity must neither hide direct exit nor postpone the drain deadline. With
// silent descendants the short idle timeout must not replace child success.
TEST_P(ProcessRunnerDescendant, successPreservedAndDrainDeadlineEnforced) {
    TestArea ta(TEST_NAME);
    const auto pidFile = ta.getPath("stray-" + GetParam() + ".pid");
    io::assureIsRemoved(pidFile);
    process::Options opts;
    opts.idleTimeout = milliseconds(800);
    const std::vector<std::string> args = {"descendant", pidFile.string(), GetParam(), "0", "0"};
    const auto start = std::chrono::steady_clock::now();
    const auto r = process::run(testChildPath(), args, opts);
    const auto elapsed = std::chrono::steady_clock::now() - start;

    EXPECT_TRUE(r.success()) << r.describe();
    EXPECT_TRUE(r.descendantsTerminated) << r.describe();
    EXPECT_FALSE(r.timedOut);
    EXPECT_EQ(r.exitCode, 0);
    EXPECT_GE(elapsed, process::kExitDrainGrace);
    // The descendant runs until it is killed: a run that ends within the limit did not wait for it
    EXPECT_LT(elapsed, process::kExitDrainGrace + kControlLimit);
    if (GetParam() == "streaming") EXPECT_GT(r.totalBytes, 0u);
    ASSERT_TRUE(waitForFile(pidFile, milliseconds(2000)));
    const auto stray = std::stoul(readText(pidFile));
    EXPECT_TRUE(processGone(stray, kControlLimit)) << "descendant " << stray << " survived";
}

INSTANTIATE_TEST_SUITE_P(portable, ProcessRunnerDescendant,
                        ::testing::Values("silent", "streaming"));

// Linux PR_SET_PDEATHSIG: when the process that spawned the child dies, the child
// is killed too. An intermediate process (forked from the test) runs the helper
// and is then SIGKILLed; the helper's child must die with it.
TEST(processRunner, childDiesWithSpawningProcess) {
    SKIP_ON_WINDOWS();
    SKIP_WITHOUT_PROC();
#ifdef __linux__
    TestArea ta(TEST_NAME);
    const fs::path pidFile = ta.getPath("child.pid");
    io::assureIsRemoved(pidFile);

    const pid_t intermediate = ::fork();
    ASSERT_NE(intermediate, -1);
    if (intermediate == 0) {
        process::Options opts;
        opts.idleTimeout = std::chrono::seconds(60);
        process::run(kSh, {"-c", "echo $$ > \"$1\"; exec sleep \"$2\"", "sh", pidFile.string(),
                           std::to_string(kStoppedChildLife.count() / 1000)},
                     opts);
        ::_exit(0);
    }

    const bool started = waitForFile(pidFile, kControlLimit);
    ::kill(intermediate, SIGKILL);
    int status = 0;
    ::waitpid(intermediate, &status, 0);
    ASSERT_TRUE(started) << "helper child did not start";

    const pid_t child = static_cast<pid_t>(std::stol(readText(pidFile)));
    ASSERT_GT(child, 0);
    // The child sleeps far longer than the test waits: gone, it was killed
    EXPECT_TRUE(processGone(child, kControlLimit)) << "child " << child << " survived its parent";
    if (!processGone(child, milliseconds(0))) ::kill(child, SIGKILL);
#endif
}

// The limit is what stops the child: the same child asking for the same memory succeeds without
// it, and with a limit above what it needs.
TEST(processRunner, memoryLimitFailsAChildThatNeedsMore) {
    SKIP_UNDER_SANITIZER(kAddressSpaceLimitUnderSanitizer);
    constexpr std::uint64_t kLimit = 256ull * 1024 * 1024;
    const auto allocate = [](const char* mib, std::uint64_t limit) {
        process::Options opts;
        opts.maxMemoryBytes = limit;
        return process::run(testChildPath(), {"allocate", mib}, opts);
    };

    const auto unlimited = allocate("1024", 0);
    EXPECT_TRUE(unlimited.success()) << unlimited.failureText(300);

    const auto within = allocate("64", kLimit);
    EXPECT_TRUE(within.success()) << within.failureText(300);

    const auto beyond = allocate("1024", kLimit);
    EXPECT_FALSE(beyond.success());
    // The failure is reported the way any failed child is, with what the child said
    EXPECT_NE(beyond.failureText(300).find("out of memory"), std::string::npos) << beyond.failureText(300);
}

TEST(processRunner, formatCommandLineQuotes) {
    const std::string s = process::formatCommandLine("/usr/bin/tool", {"plain", "with space"});
    EXPECT_EQ(s.find("/usr/bin/tool plain "), 0u) << s;
    EXPECT_NE(s.find("with space"), std::string::npos);
    EXPECT_NE(s.back(), 'e'); // the spaced argument is quoted
}

}  // namespace
