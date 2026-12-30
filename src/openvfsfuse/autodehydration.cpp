// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Nextcloud GmbH and Nextcloud contributors

#include "autodehydration.h"

#include "dehydrator.h"
#include "openvfs/openvfconstants.h"
#include "openvfs/xattr.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <string>
#include <sys/stat.h>
#include <system_error>

#include <nlohmann/json.hpp>

using namespace std::chrono_literals;
using OpenVFS::Constants::XAttributeNames::AutoDehydrationLastRun;

namespace {
constexpr std::time_t SecondsPerDay = 24 * 60 * 60;
/// Also delays the first check, to leave the time after the login to more important work.
constexpr auto CheckInterval = 10min;
}

AutoDehydration::Settings AutoDehydration::Settings::fromJson(const nlohmann::json &config)
{
    const auto read = [&config](const std::string &key, int &setting, const auto &isSupported) {
        const auto value = config.value(key, setting);
        if (isSupported(value)) {
            setting = value;
        } else {
            std::cerr << key << " does not support " << value << ", keeping the default" << std::endl;
        }
    };

    Settings out;
    out.enabled = config.value("enabled", out.enabled);
    read("cadenceDays", out.cadenceDays, [](int days) { return days == 0 || days == 1 || days == 7 || days == 30; });
    read("dehydrationThresholdDays", out.dehydrationThresholdDays, [](int days) { return days >= 0 && days <= 365; });
    read("lowDiskSpacePercent", out.lowDiskSpacePercent, [](int percent) { return percent > 0 && percent < 100; });
    return out;
}

AutoDehydration::AutoDehydration(const Settings &settings, const std::filesystem::path &root, Dehydrator &dehydrator)
    : _settings(settings)
    , _root(root)
    , _dehydrator(dehydrator)
{
}

AutoDehydration::~AutoDehydration()
{
    {
        const std::lock_guard lock(_mutex);
        _stopping = true;
    }
    _wakeUp.notify_all();
    if (_thread.joinable()) {
        _thread.join();
    }
}

void AutoDehydration::start()
{
    if (_settings.enabled) {
        _thread = std::thread(&AutoDehydration::checkRegularly, this);
    }
}

void AutoDehydration::checkRegularly()
{
    std::unique_lock lock(_mutex);
    while (!_wakeUp.wait_for(lock, CheckInterval, [this] { return _stopping.load(); })) {
        lock.unlock();
        runIfDue();
        lock.lock();
    }
}

void AutoDehydration::runIfDue()
{
    const bool onlyOnLowSpace = _settings.cadenceDays == 0;
    if (_settings.dehydrationThresholdDays == 0 || !(onlyOnLowSpace ? isDiskSpaceLow() : isCadenceOver())) {
        return;
    }

    for (const auto &[lastOpened, path] : unusedFiles()) {
        if (onlyOnLowSpace && !isDiskSpaceLow()) {
            return;
        }
        if (_dehydrator.dehydrate(path) == Dehydrator::Result::Unavailable) {
            // The run stays due, so the next check tries again.
            return;
        }
    }
    if (!onlyOnLowSpace && !_stopping) {
        storeLastRun();
    }
}

bool AutoDehydration::isDiskSpaceLow() const
{
    std::error_code error;
    const auto space = std::filesystem::space(_root, error);
    return !error && space.available < space.capacity / 100 * static_cast<std::uintmax_t>(_settings.lowDiskSpacePercent);
}

bool AutoDehydration::isCadenceOver() const
{
    const auto stored = Xattr::CPP::getxattr(_root, AutoDehydrationLastRun).value_or("");
    std::time_t lastRun = 0;
    std::from_chars(stored.data(), stored.data() + stored.size(), lastRun);
    return std::time(nullptr) - lastRun >= _settings.cadenceDays * SecondsPerDay;
}

void AutoDehydration::storeLastRun() const
{
    const auto now = std::to_string(std::time(nullptr));
    Xattr::setxattr(_root, AutoDehydrationLastRun.data(), now.data(), now.size(), 0);
}

std::vector<std::pair<std::time_t, std::filesystem::path>> AutoDehydration::unusedFiles() const
{
    const auto threshold = std::time(nullptr) - _settings.dehydrationThresholdDays * SecondsPerDay;
    std::vector<std::pair<std::time_t, std::filesystem::path>> out;
    std::error_code error;
    std::filesystem::recursive_directory_iterator it(_root, std::filesystem::directory_options::skip_permission_denied, error);
    for (; it != std::filesystem::recursive_directory_iterator() && !_stopping; it.increment(error)) {
        struct stat file = {};
        if (lstat(it->path().c_str(), &file) == 0 && file.st_atime < threshold && _dehydrator.isEligible(it->path())) {
            out.emplace_back(file.st_atime, it->path());
        }
    }
    std::ranges::sort(out);
    return out;
}
