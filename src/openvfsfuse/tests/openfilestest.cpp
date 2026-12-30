// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Nextcloud GmbH and Nextcloud contributors

#include "openfiles.h"
#include "testhelpers.h"

#include <chrono>
#include <fcntl.h>
#include <filesystem>
#include <future>
#include <unistd.h>

using namespace std::chrono_literals;

int main()
{
    const auto dir = makeTempDir();
    const auto path = dir / "file";
    const int fd = open(path.c_str(), O_CREAT | O_RDWR, 0600);

    OpenFiles openFiles;
    const auto isClosed = [&](const std::filesystem::path &file) { return openFiles.runIfClosed(file, [] { return true; }); };

    check(isClosed(path), "a file nobody opened is closed");
    check(!openFiles.runIfClosed(path, [] { return false; }), "the result of the action is returned");

    openFiles.add(fd);
    openFiles.add(fd);
    check(!isClosed(path), "a file with descriptors is open");
    openFiles.remove(fd);
    check(!isClosed(path), "a file stays open until its last descriptor is gone");

    const auto renamed = dir / "renamed";
    std::filesystem::rename(path, renamed);
    check(!isClosed(renamed), "a renamed file is still open");
    openFiles.remove(fd);
    check(isClosed(renamed), "a file is closed after its last descriptor is gone");

    {
        const OpenFiles::Hold hold(openFiles, renamed);
        check(!isClosed(renamed), "a held file is open");
    }
    check(isClosed(renamed), "a file is closed after the hold is gone");

    std::future<void> opener;
    openFiles.runIfClosed(renamed, [&] {
        opener = std::async(std::launch::async, [&] { openFiles.add(fd); });
        check(opener.wait_for(200ms) == std::future_status::timeout, "a file cannot be opened while the action runs");
        return true;
    });
    check(opener.wait_for(10s) == std::future_status::ready, "a file can be opened after the action");

    close(fd);
    std::filesystem::remove_all(dir);
    return testResult();
}
