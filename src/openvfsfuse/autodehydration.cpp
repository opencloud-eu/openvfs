// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Nextcloud GmbH and Nextcloud contributors

#include "autodehydration.h"

#include "dehydrator.h"
#include "openvfs/openvfconstants.h"
#include "openvfs/xattr.h"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <string>
#include <sys/stat.h>
#include <system_error>

using OpenVFS::Constants::XAttributeNames::AutoDehydrationLastRun;

namespace {
constexpr std::time_t SecondsPerDay = 24 * 60 * 60;
}

AutoDehydration::AutoDehydration(const Settings &settings, const std::filesystem::path &root, Dehydrator &dehydrator)
    : _settings(settings)
    , _root(root)
    , _dehydrator(dehydrator)
{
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
    if (!onlyOnLowSpace) {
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
    for (; it != std::filesystem::recursive_directory_iterator(); it.increment(error)) {
        struct stat file = {};
        if (lstat(it->path().c_str(), &file) == 0 && file.st_atime < threshold && _dehydrator.isEligible(it->path())) {
            out.emplace_back(file.st_atime, it->path());
        }
    }
    std::ranges::sort(out);
    return out;
}
