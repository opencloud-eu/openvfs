// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Nextcloud GmbH and Nextcloud contributors

#include "dehydrationfixture.h"

#include <chrono>
#include <fcntl.h>
#include <filesystem>
#include <fstream>

using namespace std::chrono_literals;
using nlohmann::json;
using OpenVFS::PlaceHolderAttributes;
using OpenVFS::Constants::PinStates;
using OpenVFS::Constants::States;
using Result = Dehydrator::Result;

namespace {

void dehydratesWithPermission()
{
    DehydrationFixture sync;
    const auto path = sync.addFile("dir/file", PinStates::OnlineOnly);
    const auto modified = std::filesystem::last_write_time(path) - 100h;
    std::filesystem::last_write_time(path, modified);

    check(sync.dehydrator.dehydrate(path) == Result::Dehydrated, "a permitted file is dehydrated");
    check(DehydrationFixture::isDehydrated(path), "the content is gone");
    check(std::filesystem::last_write_time(path) == modified, "the modification time is kept");
    const auto attributes = PlaceHolderAttributes::fromAttributes(path);
    check(attributes->size == std::string(DehydrationFixture::Content).size(), "the placeholder has the size of the content");
    check(attributes->fileId == "id-dir/file" && attributes->etag == "etag", "the placeholder still identifies the remote file");
    check(attributes->pinState == PinStates::OnlineOnly, "the pin state is kept");

    const auto messages = sync.received(2);
    check(messages.size() == 2 && messages[0].first == "V2/DEHYDRATE_FILE" && messages[1].first == "V2/DEHYDRATE_FILE_COMPLETION",
        "the client is asked first and informed afterwards");
    for (const auto &[command, arguments] : messages) {
        check(arguments["file"] == "/mount/point/dir/file" && arguments["fileId"] == "id-dir/file", command + " names the file");
    }
}

void respectsTheClient()
{
    DehydrationFixture sync;
    const auto path = sync.addFile("file");

    sync.answer = [] { return json{{"status", "REFUSED"}}; };
    check(sync.dehydrator.dehydrate(path) == Result::Skipped, "a refused file is skipped");
    sync.answer = [] { return json{{"error", "command not found"}}; };
    check(sync.dehydrator.dehydrate(path) == Result::Unavailable, "a client that cannot answer is reported");
    sync.jobs.cancelAll();
    check(sync.dehydrator.dehydrate(path) == Result::Unavailable, "a cancelled request is reported");
    check(DehydrationFixture::isUntouched(path), "a file stays untouched without permission");
}

void respectsChangesDuringTheRequest()
{
    DehydrationFixture sync;
    const auto skipsAfter = [&](const std::string &name, const std::function<void(const std::filesystem::path &)> &change) {
        const auto path = sync.addFile(name);
        sync.answer = [&] {
            change(path);
            return json{{"status", "OK"}};
        };
        check(sync.dehydrator.dehydrate(path) == Result::Skipped && std::filesystem::file_size(path) > 0, "a file is kept if it was " + name);
    };

    int fd = -1;
    skipsAfter("opened", [&](const auto &path) {
        fd = open(path.c_str(), O_RDONLY);
        sync.openFiles.add(fd);
    });
    close(fd);
    skipsAfter("modified", [](const auto &path) { std::ofstream(path) << "changed"; });
    skipsAfter("pinned", [](const auto &path) { DehydrationFixture::pin(path, PinStates::AlwaysLocal); });
}

void onlyAcceptsEligibleFiles()
{
    DehydrationFixture sync;
    const auto isEligible = [&](const auto &path) { return sync.dehydrator.isEligible(path); };

    check(isEligible(sync.addFile("inherited")), "an unpinned file is eligible");
    check(isEligible(sync.addFile("unspecified", PinStates::Unspecified)), "a file without a specified pin state is eligible");
    check(isEligible(sync.addFile("onlineonly", PinStates::OnlineOnly)), "an online only file is eligible");
    check(!isEligible(sync.addFile("alwayslocal", PinStates::AlwaysLocal)), "an always local file is not eligible");
    check(!isEligible(sync.addFile("excluded", PinStates::Excluded)), "an excluded file is not eligible");

    const auto nested = sync.addFile("parent/child/file");
    DehydrationFixture::pin(sync.root, PinStates::AlwaysLocal);
    check(!isEligible(nested), "the pin state of the sync root is inherited");
    DehydrationFixture::pin(sync.root / "parent", PinStates::OnlineOnly);
    check(isEligible(nested), "the pin state of the closest folder counts");

    const auto setAttributes = [&](const std::string &name, const std::function<void(PlaceHolderAttributes &)> &change) {
        auto attributes = *PlaceHolderAttributes::fromAttributes(sync.addFile("parent/" + name));
        change(attributes);
        DehydrationFixture::store(attributes);
        return attributes.absolutePath;
    };
    check(!isEligible(setAttributes("hydrating", [](auto &attributes) { attributes.state = States::Hydrating; })), "a file being hydrated is not eligible");
    check(!isEligible(setAttributes("new", [](auto &attributes) { attributes.fileId.clear(); })), "a file unknown to the server is not eligible");

    const auto plain = sync.root / "parent/plain";
    std::ofstream(plain) << "content";
    check(!isEligible(plain), "a file without placeholder data is not eligible");
    const auto corrupt = sync.addFile("parent/corrupt");
    Xattr::setxattr(corrupt, OpenVFS::Constants::XAttributeNames::Data.data(), "garbage", 7, 0);
    check(!isEligible(corrupt), "a file with invalid placeholder data is not eligible");
    check(!isEligible(sync.addFile("parent/\xff")), "a file whose name cannot be sent to the client is not eligible");

    const auto linked = sync.addFile("parent/linked");
    std::filesystem::create_hard_link(linked, sync.root / "parent/other name");
    check(!isEligible(linked), "a hard linked file is not eligible");
    check(!isEligible(sync.root / "parent"), "a folder is not eligible");
}
}

int main()
{
    dehydratesWithPermission();
    respectsTheClient();
    respectsChangesDuringTheRequest();
    onlyAcceptsEligibleFiles();
    return testResult();
}
