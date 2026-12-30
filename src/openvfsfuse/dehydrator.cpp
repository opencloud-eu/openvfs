// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Nextcloud GmbH and Nextcloud contributors

#include "dehydrator.h"

#include "openfiles.h"
#include "openvfs/xattr.h"
#include "sharedmap.h"
#include "socketthread.h"

#include <chrono>
#include <sys/stat.h>
#include <system_error>
#include <tuple>

#include <nlohmann/json.hpp>

using namespace std::chrono_literals;
using OpenVFS::PlaceHolderAttributes;
using OpenVFS::Constants::PinStates;
using OpenVFS::Constants::States;

namespace {
constexpr auto PermissionTimeout = 30s;

/// Differs once the file at @p path was modified or replaced.
auto contentVersion(const std::filesystem::path &path)
{
    struct stat file = {};
    lstat(path.c_str(), &file);
    std::error_code ignored;
    return std::tuple{file.st_ino, file.st_size, std::filesystem::last_write_time(path, ignored)};
}
}

Dehydrator::Dehydrator(const std::filesystem::path &root, const std::filesystem::path &mountPoint, OpenFiles &openFiles, SharedMap &jobs,
    SocketThread &socketThread, std::atomic<int> &transferId)
    : _root(root)
    , _mountPoint(mountPoint)
    , _openFiles(openFiles)
    , _jobs(jobs)
    , _socketThread(socketThread)
    , _transferId(transferId)
{
}

bool Dehydrator::isEligible(const std::filesystem::path &path) const
{
    return eligibleAttributes(path).has_value();
}

Dehydrator::Result Dehydrator::dehydrate(const std::filesystem::path &path)
{
    const auto version = contentVersion(path);
    const auto attributes = eligibleAttributes(path);
    if (!attributes) {
        return Result::Skipped;
    }

    const auto request = message("V2/DEHYDRATE_FILE", *attributes);
    // Without a path, no open() mistakes the job for a hydration it can join.
    _jobs.insert(request->id, HydJob{._state = HydJobState::Running, ._refs = 1, ._path = {}});
    const auto permission = _socketThread.PostMsg(request) ? _jobs.waitForJob(request->id, PermissionTimeout) : HydJobResult::Failed;
    _jobs.remove(request->id);
    if (permission != HydJobResult::Succeeded) {
        return permission == HydJobResult::Refused ? Result::Skipped : Result::Unavailable;
    }

    // The file may have been opened, modified or pinned while the client decided.
    const bool dehydrated = _openFiles.runIfClosed(path, [&] {
        const auto current = eligibleAttributes(path);
        return current && contentVersion(path) == version && replaceByPlaceholder(*current);
    });
    if (!dehydrated) {
        return Result::Skipped;
    }
    _socketThread.PostMsg(message("V2/DEHYDRATE_FILE_COMPLETION", *attributes));
    return Result::Dehydrated;
}

std::optional<PlaceHolderAttributes> Dehydrator::eligibleAttributes(const std::filesystem::path &path) const
{
    try {
        struct stat file = {};
        // The other names of a hard link may be outside of the sync root.
        if (lstat(path.c_str(), &file) == -1 || !S_ISREG(file.st_mode) || file.st_nlink != 1 || file.st_size == 0) {
            return {};
        }
        auto attributes = PlaceHolderAttributes::fromAttributes(path);
        if (!attributes || attributes->state != States::Hydrated || attributes->fileId.empty()) {
            return {};
        }
        const auto pinState = effectivePinState(path);
        if (pinState == PinStates::AlwaysLocal || pinState == PinStates::Excluded) {
            return {};
        }
        // Throws if the name is not valid UTF-8 and cannot be sent to the client.
        std::ignore = nlohmann::json(path.native()).dump();
        return attributes;
    } catch (const std::exception &) {
        // The placeholder data or the name is invalid.
        return {};
    }
}

PinStates Dehydrator::effectivePinState(std::filesystem::path path) const
{
    while (true) {
        const auto attributes = PlaceHolderAttributes::fromAttributes(path);
        const auto pinState = attributes ? attributes->pinState : PinStates::Inherited;
        if (pinState != PinStates::Inherited || path == _root) {
            return pinState;
        }
        path = path.parent_path();
    }
}

std::shared_ptr<MsgData> Dehydrator::message(const std::string &command, const PlaceHolderAttributes &attributes) const
{
    auto out = std::make_shared<MsgData>();
    out->msg = command;
    out->file = _mountPoint / attributes.absolutePath.lexically_relative(_root);
    out->fileId = attributes.fileId;
    out->id = ++_transferId;
    out->requester = "openvfs";
    return out;
}

bool Dehydrator::replaceByPlaceholder(PlaceHolderAttributes attributes)
{
    const auto &path = attributes.absolutePath;
    std::error_code error;
    const auto modified = std::filesystem::last_write_time(path, error);
    attributes.size = std::filesystem::file_size(path, error);
    attributes.state = States::DeHydrated;
    const auto data = attributes.toData();

    // The state has to change first: an empty file that still counts as hydrated
    // looks like a local change, and the client would upload it.
    if (Xattr::setxattr(path, OpenVFS::Constants::XAttributeNames::Data.data(), reinterpret_cast<const char *>(data.data()), data.size(), 0) < 0) {
        return false;
    }
    std::filesystem::resize_file(path, 0, error);
    if (error) {
        return false;
    }
    std::filesystem::last_write_time(path, modified, error);
    return true;
}
