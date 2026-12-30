// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Nextcloud GmbH and Nextcloud contributors

#include "autodehydration.h"
#include "dehydrationfixture.h"

#include <chrono>
#include <ctime>
#include <fcntl.h>
#include <filesystem>
#include <string>
#include <sys/stat.h>
#include <tuple>
#include <utility>

using nlohmann::json;
using OpenVFS::Constants::PinStates;

namespace {

constexpr auto Untouched = &DehydrationFixture::isUntouched;
constexpr auto Dehydrated = &DehydrationFixture::isDehydrated;

std::filesystem::path addFileOpenedDaysAgo(DehydrationFixture &sync, const std::string &name, int days, PinStates pinState = PinStates::Inherited)
{
    const auto path = sync.addFile(name, pinState);
    const timespec times[2] = {{.tv_sec = std::time(nullptr) - days * 24 * 60 * 60, .tv_nsec = 0}, {.tv_sec = 0, .tv_nsec = UTIME_OMIT}};
    utimensat(AT_FDCWD, path.c_str(), times, 0);
    return path;
}

void setLastRunDaysAgo(const DehydrationFixture &sync, int days)
{
    const auto time = std::to_string(std::time(nullptr) - days * 24 * 60 * 60);
    Xattr::setxattr(sync.root, OpenVFS::Constants::XAttributeNames::AutoDehydrationLastRun.data(), time.data(), time.size(), 0);
}

void readsTheSettings()
{
    const auto defaults = AutoDehydration::Settings::fromJson(json::object());
    check(!defaults.enabled && defaults.cadenceDays == 0 && defaults.dehydrationThresholdDays == 30 && defaults.lowDiskSpacePercent == 10,
        "missing settings have their default");

    const auto custom =
        AutoDehydration::Settings::fromJson({{"enabled", true}, {"cadenceDays", 7}, {"dehydrationThresholdDays", 365}, {"lowDiskSpacePercent", 99}});
    check(custom.enabled && custom.cadenceDays == 7 && custom.dehydrationThresholdDays == 365 && custom.lowDiskSpacePercent == 99, "settings are read");

    for (const auto &[cadence, threshold, percent] : {std::tuple{2, -1, 0}, std::tuple{-7, 366, 100}}) {
        const auto invalid =
            AutoDehydration::Settings::fromJson({{"cadenceDays", cadence}, {"dehydrationThresholdDays", threshold}, {"lowDiskSpacePercent", percent}});
        check(
            invalid.cadenceDays == 0 && invalid.dehydrationThresholdDays == 30 && invalid.lowDiskSpacePercent == 10, "unsupported settings keep their default");
    }
}

void dehydratesUnusedFiles()
{
    DehydrationFixture sync;
    const auto unused = addFileOpenedDaysAgo(sync, "dir/unused", 15);
    const auto used = addFileOpenedDaysAgo(sync, "dir/used", 13);
    const auto pinned = addFileOpenedDaysAgo(sync, "dir/pinned", 15, PinStates::AlwaysLocal);

    AutoDehydration({.cadenceDays = 7, .dehydrationThresholdDays = 14}, sync.root, sync.dehydrator).runIfDue();
    check(Dehydrated(unused), "a file is dehydrated once it was not opened for the threshold");
    check(Untouched(used), "a file that was opened within the threshold is kept");
    check(Untouched(pinned), "a pinned file is kept");
}

void neverDehydratesWithoutThreshold()
{
    DehydrationFixture sync;
    const auto unused = addFileOpenedDaysAgo(sync, "unused", 1000);

    AutoDehydration({.cadenceDays = 1, .dehydrationThresholdDays = 0}, sync.root, sync.dehydrator).runIfDue();
    check(Untouched(unused), "a threshold of 0 days never dehydrates");
}

void followsTheCadence()
{
    DehydrationFixture sync;
    AutoDehydration weekly({.cadenceDays = 7}, sync.root, sync.dehydrator);
    weekly.runIfDue();

    const auto unused = addFileOpenedDaysAgo(sync, "unused", 31);
    weekly.runIfDue();
    check(Untouched(unused), "a second run waits for the cadence");
    setLastRunDaysAgo(sync, 6);
    weekly.runIfDue();
    check(Untouched(unused), "a run is not due before the cadence is over");
    setLastRunDaysAgo(sync, 7);
    weekly.runIfDue();
    check(Dehydrated(unused), "a run is due once the cadence is over");
}

void handlesTheAnswersOfTheClient()
{
    DehydrationFixture sync;
    AutoDehydration daily({.cadenceDays = 1}, sync.root, sync.dehydrator);
    const auto oldest = addFileOpenedDaysAgo(sync, "oldest", 50);
    const auto old = addFileOpenedDaysAgo(sync, "old", 40);

    sync.answer = [] { return json{{"error", "offline"}}; };
    daily.runIfDue();
    check(sync.received(1).size() == 1 && Untouched(oldest) && Untouched(old), "a run ends when the client cannot answer");

    sync.answer = [first = true]() mutable { return json{{"status", std::exchange(first, false) ? "REFUSED" : "OK"}}; };
    daily.runIfDue();
    check(Untouched(oldest), "a run that ended early is repeated, starting with the oldest file");
    check(Dehydrated(old), "a refused file does not keep others from being dehydrated");
}

void dependsOnDiskSpaceWithoutCadence()
{
    DehydrationFixture sync;
    const auto unused = addFileOpenedDaysAgo(sync, "unused", 31);
    const auto used = addFileOpenedDaysAgo(sync, "used", 29);

    AutoDehydration({.lowDiskSpacePercent = 0}, sync.root, sync.dehydrator).runIfDue();
    check(Untouched(unused), "all files are kept while there is enough disk space");
    AutoDehydration({.lowDiskSpacePercent = 100}, sync.root, sync.dehydrator).runIfDue();
    check(Dehydrated(unused), "an unused file is dehydrated while disk space is low");
    check(Untouched(used), "a file in use is kept even while disk space is low");
}

void stopsInTheBackground()
{
    DehydrationFixture sync;
    const auto start = std::chrono::steady_clock::now();
    {
        AutoDehydration autoDehydration({.enabled = true}, sync.root, sync.dehydrator);
        autoDehydration.start();
    }
    check(std::chrono::steady_clock::now() - start < std::chrono::seconds(10), "the background thread ends without waiting for the next check");
}
}

int main()
{
    readsTheSettings();
    dehydratesUnusedFiles();
    neverDehydratesWithoutThreshold();
    followsTheCadence();
    handlesTheAnswersOfTheClient();
    dependsOnDiskSpaceWithoutCadence();
    stopsInTheBackground();
    return testResult();
}
