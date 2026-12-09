/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// Deterministic child modes for process supervision and lock crash tests.
#include <chrono>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "buildlock.h"
#include "fs.h"

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace {
using std::chrono::milliseconds;

void delay(int ms) { std::this_thread::sleep_for(milliseconds(ms)); }

void closeOutput() {
#ifdef _WIN32
    // stdout/stderr use the same inherited pipe HANDLE. Close the CRT handles
    // and the OS handles (a CRT implementation may have duplicated them).
    const HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    const HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
    _close(1);
    _close(2);
    CloseHandle(out);
    if (err != out) CloseHandle(err);
    SetStdHandle(STD_OUTPUT_HANDLE, nullptr);
    SetStdHandle(STD_ERROR_HANDLE, nullptr);
#else
    ::close(STDOUT_FILENO);
    ::close(STDERR_FILENO);
#endif
}

// Line server for the session tests: one reply per request line, flushed at once, until
// stdin reaches EOF (the way a persistent helper ends). `stderrBytes` > 0: each request first
// makes the child write that many bytes of numbered 64-byte lines to stderr, which the parent
// must drain for the reply to come.
int serveLines(size_t stderrBytes) {
    std::string line;
    while (std::getline(std::cin, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        for (size_t written = 0, i = 0; written < stderrBytes; written += 64, ++i) {
            char text[65];
            std::snprintf(text, sizeof(text), "%-63.63s\n", ("flood-line-" + std::to_string(i)).c_str());
            std::fwrite(text, 1, 64, stderr);
        }
        std::fflush(stderr);
        std::fputs(("echo:" + line + "\n").c_str(), stdout);
        std::fflush(stdout);
    }
    return 0;
}

// Writes `size` bytes to the standard error handle, as the flood does (no CRT buffer)
void writeStderr(const char* data, size_t size) {
#ifdef _WIN32
    DWORD written = 0;
    WriteFile(GetStdHandle(STD_ERROR_HANDLE), data, static_cast<DWORD>(size), &written, nullptr);
#else
    const ssize_t written = ::write(STDERR_FILENO, data, size);
#endif
    (void)written;
}

// Tells the parent, through the handshake channel it created at `path` (a FIFO, or a named pipe on
// Windows), that what was written before is there: one byte, then the channel is closed. The
// parent waits for it without reading anything of the child, so what the child wrote stays in its
// pipes. False when the channel cannot be opened.
bool signalHandshake(const char* path) {
#ifdef _WIN32
    const HANDLE channel = CreateFileA(path, GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (channel == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    const bool ok = WriteFile(channel, "r", 1, &written, nullptr) && written == 1;
    CloseHandle(channel);
    return ok;
#else
    const int channel = ::open(path, O_WRONLY);
    if (channel < 0) return false;
    const bool ok = ::write(channel, "r", 1) == 1;
    ::close(channel);
    return ok;
#endif
}

// Writes 64-byte lines to stderr from several threads for `ms` milliseconds without ever
// reading stdin, then exits 0. Several writers and (on Linux) a pipe of 1 MiB keep the parent's
// end readable at every moment, as a child that never stops talking does. With a `handshake`
// channel (signalHandshake), one complete line is written to stderr first and the parent told,
// so that the parent finds stderr readable from the first moment it looks, however late the
// writers start.
int floodStderr(int ms, const char* handshake) {
#ifdef F_SETPIPE_SZ
    ::fcntl(STDERR_FILENO, F_SETPIPE_SZ, 1024 * 1024);
#endif
    if (handshake != nullptr) {
        static const char kFirst[] = "flood-ready\n";
        writeStderr(kFirst, sizeof(kFirst) - 1);
        if (!signalHandshake(handshake)) return 4;
    }
    const auto until = std::chrono::steady_clock::now() + milliseconds(ms);
    const auto writer = [until] {
        std::string chunk(64 * 1024, 'e');
        for (size_t end = 63; end < chunk.size(); end += 64) chunk[end] = '\n';
        while (std::chrono::steady_clock::now() < until) writeStderr(chunk.data(), chunk.size());
    };
    std::vector<std::thread> writers;
    for (int i = 0; i < 4; ++i) writers.emplace_back(writer);
    for (auto& thread : writers) thread.join();
    return 0;
}

// Takes `mib` MiB from the heap and writes to every page of it, so the memory is really used
// and not only reserved. Exit 0 when it got them; when the allocation is refused (a memory limit
// of the process) it says so and exits 3.
int allocateMemory(size_t mib) {
    const size_t bytes = mib * 1024 * 1024;
    volatile char* block = static_cast<volatile char*>(std::malloc(bytes));
    if (block == nullptr) {
        std::fprintf(stderr, "out of memory: %zu MiB refused\n", mib);
        return 3;
    }
    for (size_t offset = 0; offset < bytes; offset += 4096) block[offset] = 1;
    std::printf("allocated %zu MiB\n", mib);
    std::fflush(stdout);
    std::free(const_cast<char*>(block));
    return 0;
}

int descendantWorker(const std::string& activity) {
    const std::string chunk(64 * 1024, 'x');
    for (;;) {
        if (activity == "streaming") {
            std::fwrite(chunk.data(), 1, chunk.size(), stdout);
            std::fflush(stdout);
        }
        delay(1);
    }
}

unsigned long spawnDescendant(const fs::path& self, const std::string& activity) {
#ifdef _WIN32
    const std::wstring executable = fs::absolute(self).wstring();
    const std::string mode = " descendant-worker " + activity;
    std::wstring command = L"\"" + executable + L"\"" + std::wstring(mode.begin(), mode.end());
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    startup.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    startup.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    PROCESS_INFORMATION child{};
    if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, TRUE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &startup, &child)) return 0;
    const DWORD pid = child.dwProcessId;
    CloseHandle(child.hThread);
    CloseHandle(child.hProcess);
    return pid;
#else
    (void)self;
    const pid_t child = ::fork();
    if (child == 0) ::_exit(descendantWorker(activity));
    return child < 0 ? 0 : static_cast<unsigned long>(child);
#endif
}

// An argument as the bytes it stands for: \n is a line feed, \r a carriage return and \\ a backslash
std::string unescape(const std::string& text) {
    std::string out;
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\\' && i + 1 < text.size()) {
            const char next = text[++i];
            out.push_back(next == 'n' ? '\n' : next == 'r' ? '\r' : next);
        } else {
            out.push_back(text[i]);
        }
    }
    return out;
}

// Writes each of the arguments from `first` on as one write of its own to stdout (escapes as above), waits
// `delayMs` after each, then ends with `exitCode`: the way a tool prints, in pieces that end anywhere
int writeChunks(char** args, int count, int delayMs, int exitCode) {
    for (int i = 0; i < count; ++i) {
        const std::string chunk = unescape(args[i]);
        std::fwrite(chunk.data(), 1, chunk.size(), stdout);
        std::fflush(stdout);
        delay(delayMs);
    }
    return exitCode;
}
} // namespace

int main(int argc, char** argv) {
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
    _setmode(_fileno(stderr), _O_BINARY);
#endif
    // External tool runners control their arguments. An environment override
    // lets their tests use this real executable without needing shell scripts.
    if (const char* overrideMode = std::getenv("DDB_TEST_CHILD_MODE")) {
        if (std::string(overrideMode) == "no-output") return 0;
        if (std::string(overrideMode) == "fail") {
            std::fputs("boom: the tool rejected its input\n", stderr);
            return 1;
        }
        if (std::string(overrideMode) == "idle") for (;;) delay(1000);
    }
    if (argc < 2) return 2;
    const std::string mode = argv[1];
    if (mode == "exit") {
        if (argc < 3) return 2;
        std::fputs("hello\n", stdout);
        return std::stoi(argv[2]);
    }
    if (mode == "close-output") {
        if (argc < 4) return 2;
        std::fputs("before-close\n", stdout);
        std::fflush(stdout);
        closeOutput();
        delay(std::stoi(argv[2]));
        return std::stoi(argv[3]);
    }
    if (mode == "descendant-worker")
        return argc < 3 ? 2 : descendantWorker(argv[2]);
    if (mode == "descendant") {
        // descendant PID file, output mode, direct-child lifetime, direct exit code.
        if (argc < 6) return 2;
        const auto pid = spawnDescendant(argv[0], argv[3]);
        if (!pid) return 3;
        {
            std::ofstream ready(argv[2]);
            ready << pid;
        }
        delay(std::stoi(argv[4]));
        return std::stoi(argv[5]);
    }
    if (mode == "allocate") return argc < 3 ? 2 : allocateMemory(std::stoul(argv[2]));
    if (mode == "echo") return serveLines(0);
    if (mode == "flood-echo") return argc < 3 ? 2 : serveLines(std::stoul(argv[2]));
    // <ms> [<handshake channel>]
    if (mode == "flood-stderr") return argc < 3 ? 2 : floodStderr(std::stoi(argv[2]), argc > 3 ? argv[3] : nullptr);
    if (mode == "partial-eof") {
        // an unterminated line, then the end of stdout
        std::fputs("partial", stdout);
        std::fflush(stdout);
        return 0;
    }
    if (mode == "long-line") {
        if (argc < 3) return 2;
        const std::string text(std::stoul(argv[2]), 'x');
        std::fputs((text + "\n").c_str(), stdout);
        std::fflush(stdout);
        return 0;
    }
    if (mode == "write-chunks") {
        // <delay in ms after each chunk> <exit code> <chunk>...
        if (argc < 4) return 2;
        return writeChunks(argv + 4, argc - 4, std::stoi(argv[2]), std::stoi(argv[3]));
    }
    if (mode == "print-env") {
        if (argc < 3) return 2;
        const char* value = std::getenv(argv[2]);
        std::fputs(((value ? std::string(value) : std::string("<unset>")) + "\n").c_str(), stdout);
        std::fflush(stdout);
        return 0;
    }
    if (mode == "fail-stderr") {
        // a diagnostic on stderr and the exit code argv[2]
        if (argc < 3) return 2;
        std::fputs("boom\n", stderr);
        std::fflush(stderr);
        return std::stoi(argv[2]);
    }
    if (mode == "hold-lock") {
        if (argc < 4) return 2;
        try {
            ddb::BuildLock lock(argv[2], false);
            {
                std::ofstream ready(argv[3]);
                ready << "ready";
            }
            for (;;) delay(1000);
        } catch (...) {
            return 1;
        }
    }
    return 2;
}
