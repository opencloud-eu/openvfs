// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Nextcloud GmbH and Nextcloud contributors

#pragma once

#include "dehydrator.h"
#include "openfiles.h"
#include "openvfs/xattr.h"
#include "sharedmap.h"
#include "socketthread.h"
#include "testhelpers.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

/**
 * A sync root with hydrated files, and a stand-in for the desktop client that
 * answers the dehydration requests over a real socket.
 */
class DehydrationFixture
{
public:
    static constexpr auto Content = "content";

    DehydrationFixture()
    {
        std::filesystem::create_directory(root);
        const auto socketPath = _dir / "s";
        const int server = listenOn(socketPath);
        socketThread.CreateThread(socketPath);
        _connection = accept(server, nullptr, nullptr);
        close(server);
        _client = std::thread([this] { answerRequests(); });
    }

    ~DehydrationFixture()
    {
        shutdown(_connection, SHUT_RDWR);
        _client.join();
        socketThread.ExitThread();
        close(_connection);
        std::filesystem::remove_all(_dir);
    }

    std::filesystem::path addFile(const std::string &name, OpenVFS::Constants::PinStates pinState = OpenVFS::Constants::PinStates::Inherited)
    {
        const auto path = root / name;
        std::filesystem::create_directories(path.parent_path());
        std::ofstream(path) << Content;
        auto attributes = OpenVFS::PlaceHolderAttributes::create(path, "etag", "id-" + name, 0);
        attributes.state = OpenVFS::Constants::States::Hydrated;
        attributes.pinState = pinState;
        store(attributes);
        return path;
    }

    static void pin(const std::filesystem::path &path, OpenVFS::Constants::PinStates pinState)
    {
        auto attributes = OpenVFS::PlaceHolderAttributes::fromAttributes(path).value_or(OpenVFS::PlaceHolderAttributes::create(path, {}, {}, 0));
        attributes.pinState = pinState;
        store(attributes);
    }

    static void store(const OpenVFS::PlaceHolderAttributes &attributes)
    {
        const auto data = attributes.toData();
        Xattr::setxattr(attributes.absolutePath, OpenVFS::Constants::XAttributeNames::Data.data(), reinterpret_cast<const char *>(data.data()), data.size(), 0);
    }

    static bool isDehydrated(const std::filesystem::path &path)
    {
        const auto attributes = OpenVFS::PlaceHolderAttributes::fromAttributes(path);
        return attributes && attributes->state == OpenVFS::Constants::States::DeHydrated && std::filesystem::file_size(path) == 0;
    }

    static bool isUntouched(const std::filesystem::path &path)
    {
        const auto attributes = OpenVFS::PlaceHolderAttributes::fromAttributes(path);
        return (!attributes || attributes->state != OpenVFS::Constants::States::DeHydrated) && std::filesystem::file_size(path) == std::string(Content).size();
    }

private:
    const std::filesystem::path _dir = makeTempDir();

public:
    const std::filesystem::path root = _dir / "root";
    const std::filesystem::path mountPoint = "/mount/point";

    /// Called for each request, returns the arguments of the answer.
    std::function<nlohmann::json()> answer = [] { return nlohmann::json{{"status", "OK"}}; };

    using Messages = std::vector<std::pair<std::string, nlohmann::json>>;
    /// The commands and arguments the client received so far. Waits for a
    /// moment until there are at least @p count.
    Messages received(size_t count)
    {
        std::unique_lock lock(_mutex);
        _messageReceived.wait_for(lock, std::chrono::seconds(5), [&] { return _received.size() >= count; });
        return _received;
    }

    OpenFiles openFiles;
    SharedMap jobs;
    SocketThread socketThread{"TestSocketThread", jobs};
    std::atomic<int> transferId = 0;
    Dehydrator dehydrator{root, mountPoint, openFiles, jobs, socketThread, transferId};

private:
    void answerRequests()
    {
        std::string buffer;
        char chunk[4096];
        for (ssize_t n = 0; (n = read(_connection, chunk, sizeof(chunk))) > 0;) {
            buffer.append(chunk, static_cast<size_t>(n));
            for (size_t end = 0; (end = buffer.find('\n')) != std::string::npos; buffer.erase(0, end + 1)) {
                const auto separator = buffer.find(':');
                const auto command = buffer.substr(0, separator);
                if (command == "VERSION") {
                    continue;
                }
                const auto message = nlohmann::json::parse(buffer.substr(separator + 1, end - separator - 1));
                {
                    const std::lock_guard lock(_mutex);
                    _received.emplace_back(command, message["arguments"]);
                }
                _messageReceived.notify_all();
                if (command == "V2/DEHYDRATE_FILE") {
                    const auto reply = command + "_RESULT:" + nlohmann::json{{"id", message["id"]}, {"arguments", answer()}}.dump() + "\n";
                    // The connection may already be closed at the end of a test.
                    send(_connection, reply.data(), reply.size(), MSG_NOSIGNAL);
                }
            }
        }
    }

    std::mutex _mutex;
    std::condition_variable _messageReceived;
    Messages _received;
    int _connection = -1;
    std::thread _client;
};
