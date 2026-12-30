// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Nextcloud GmbH and Nextcloud contributors

#pragma once

#include "openvfs/openvfs.h"

#include <atomic>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>

class OpenFiles;
class SharedMap;
class SocketThread;
struct MsgData;

/**
 * Turns hydrated files back into dehydrated placeholders, once the desktop
 * client permits it.
 */
class Dehydrator
{
public:
    enum class Result {
        Dehydrated,
        Skipped, ///< this file has to stay hydrated
        Unavailable, ///< the client cannot answer, so no file can be dehydrated for now
    };

    /**
     * @p root is the sync root as the daemon accesses it, @p mountPoint is the
     * path under which the client knows it.
     */
    Dehydrator(const std::filesystem::path &root, const std::filesystem::path &mountPoint, OpenFiles &openFiles, SharedMap &jobs, SocketThread &socketThread,
        std::atomic<int> &transferId);

    /// Whether the file below the root may be dehydrated, as far as the daemon can tell without the client.
    [[nodiscard]] bool isEligible(const std::filesystem::path &path) const;

    /// Dehydrate the file below the root. Blocks while the client decides.
    Result dehydrate(const std::filesystem::path &path);

private:
    [[nodiscard]] std::optional<OpenVFS::PlaceHolderAttributes> eligibleAttributes(const std::filesystem::path &path) const;
    [[nodiscard]] OpenVFS::Constants::PinStates effectivePinState(std::filesystem::path path) const;
    [[nodiscard]] std::shared_ptr<MsgData> message(const std::string &command, const OpenVFS::PlaceHolderAttributes &attributes) const;
    static bool replaceByPlaceholder(OpenVFS::PlaceHolderAttributes attributes);

    std::filesystem::path _root;
    std::filesystem::path _mountPoint;
    OpenFiles &_openFiles;
    SharedMap &_jobs;
    SocketThread &_socketThread;
    std::atomic<int> &_transferId;
};
