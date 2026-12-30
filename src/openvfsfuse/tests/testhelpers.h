// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 toxicphreAK

#pragma once

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

inline int failures = 0;

inline void check(bool ok, const std::string &what)
{
    std::cerr << (ok ? "ok   : " : "FAIL : ") << what << std::endl;
    if (!ok) {
        ++failures;
    }
}

/// Keep the path short and out of the (potentially deeply nested) build
/// directory, so that a socket path in it fits into sockaddr_un::sun_path.
inline std::filesystem::path makeTempDir()
{
    char tmpl[] = "/tmp/openvfs-test-XXXXXX";
    const char *dir = mkdtemp(tmpl);
    if (!dir) {
        std::cerr << "Failed to create a temporary directory" << std::endl;
        std::exit(2);
    }
    return dir;
}

inline int listenOn(const std::string &path)
{
    const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
    if (bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0 || listen(fd, 1) != 0) {
        std::cerr << "Failed to listen on " << path << ": " << std::strerror(errno) << std::endl;
        std::exit(2);
    }
    return fd;
}

inline void writeAll(int fd, const std::string &data)
{
    size_t offset = 0;
    while (offset < data.size()) {
        const ssize_t n = write(fd, data.data() + offset, data.size() - offset);
        if (n <= 0) {
            return;
        }
        offset += static_cast<size_t>(n);
    }
}

/// Print the summary and return the exit code of the test.
inline int testResult()
{
    std::cerr << (failures == 0 ? "All checks passed" : std::to_string(failures) + " check(s) failed") << std::endl;
    return failures == 0 ? 0 : 1;
}
