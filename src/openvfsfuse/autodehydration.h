// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Nextcloud GmbH and Nextcloud contributors

#pragma once

#include <atomic>
#include <condition_variable>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json_fwd.hpp>

class Dehydrator;

/**
 * Frees up disk space by dehydrating the files nobody opened for a while.
 */
class AutoDehydration
{
public:
    struct Settings
    {
        bool enabled = false;
        int cadenceDays = 0; ///< days between two runs, 0 to run only while disk space is low
        int dehydrationThresholdDays = 30; ///< days a file has to stay unopened, 0 to never dehydrate
        int lowDiskSpacePercent = 10; ///< disk space is low while less than this is available

        /// Read the settings from the config file. Missing and unsupported values keep their default.
        static Settings fromJson(const nlohmann::json &config);
    };

    AutoDehydration(const Settings &settings, const std::filesystem::path &root, Dehydrator &dehydrator);
    /// Ends the background thread. Does not interrupt a request to the client, see SharedMap::cancelAll().
    ~AutoDehydration();

    /// Check regularly in a background thread whether a run is due, if enabled in the settings.
    void start();

    /**
     * Dehydrate the unused files if a run is due.
     *
     * With a cadence, all unused files are dehydrated. Without one, only as many
     * as it takes until disk space is no longer low, starting with the file that
     * was not opened for the longest time.
     */
    void runIfDue();

private:
    void checkRegularly();
    [[nodiscard]] bool isDiskSpaceLow() const;
    [[nodiscard]] bool isCadenceOver() const;
    void storeLastRun() const;
    /// The eligible files with the time they were last opened, oldest first.
    [[nodiscard]] std::vector<std::pair<std::time_t, std::filesystem::path>> unusedFiles() const;

    Settings _settings;
    std::filesystem::path _root;
    Dehydrator &_dehydrator;

    std::thread _thread;
    std::mutex _mutex;
    std::condition_variable _wakeUp;
    std::atomic<bool> _stopping = false;
};
