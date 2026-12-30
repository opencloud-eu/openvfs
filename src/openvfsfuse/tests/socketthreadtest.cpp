// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 toxicphreAK

/*
 * Drives SocketThread and SharedMap over a real AF_UNIX socket, standing in for
 * the desktop client. Covers the stream framing and the hydration wait, both of
 * which are timing dependent and regress silently.
 */

#include "socketthread.h"
#include "sharedmap.h"
#include "testhelpers.h"

#include <chrono>
#include <filesystem>
#include <future>
#include <iostream>
#include <memory>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

using namespace std::chrono_literals;

namespace {

std::string resultMessage(const std::string &command, int id, const std::string &argumentsBody)
{
    return command + "_RESULT:{\"id\":\"" + std::to_string(id) + "\",\"arguments\":{" + argumentsBody + "}}\n";
}

std::string hydrateResult(int id, const std::string &argumentsBody)
{
    return resultMessage("V2/HYDRATE_FILE", id, argumentsBody);
}

std::string dehydrateResult(int id, const std::string &argumentsBody)
{
    return resultMessage("V2/DEHYDRATE_FILE", id, argumentsBody);
}
}

int main()
{
    const std::string socketPath = makeTempDir() / "s";
    const int server = listenOn(socketPath);

    SharedMap jobs;
    SocketThread socketThread("TestSocketThread", jobs);
    socketThread.CreateThread(socketPath);

    const int client = accept(server, nullptr, nullptr);
    if (client < 0) {
        std::cerr << "SocketThread did not connect" << std::endl;
        return 2;
    }

    // Register a job the way openVFSfuse_open() does, before posting it.
    const auto post = [&](int id) {
        auto data = std::make_shared<MsgData>();
        data->msg = "V2/HYDRATE_FILE";
        data->file = "/tmp/some/file" + std::to_string(id);
        data->id = id;
        bool created = false;
        jobs.joinOrCreate(data->file, id, created);
        socketThread.PostMsg(data);
    };

    // A message split across two writes must not be acted on until it is complete.
    writeAll(client, "VERSION:1.2.3:2");
    std::this_thread::sleep_for(750ms);
    check(jobs.desktopClientPid() == 0, "an incomplete message is not dispatched");
    writeAll(client, ":4242\n");
    std::this_thread::sleep_for(750ms);
    check(jobs.desktopClientPid() == 4242, "a message split across two writes is reassembled");

    // A reply well past any single read buffer must arrive as one message. An
    // error string carrying a path and a description clears 1 KB easily.
    post(101);
    writeAll(client, hydrateResult(101, "\"error\":\"" + std::string(8000, 'E') + "\""));
    check(jobs.waitForJob(101, 10s) == HydJobResult::Failed, "an 8 KB reply is parsed as a single message");

    // Several replies batched into one write must all be dispatched.
    post(102);
    post(103);
    writeAll(client, hydrateResult(102, "\"status\":\"OK\"") + hydrateResult(103, "\"status\":\"FAILED\""));
    check(jobs.waitForJob(102, 10s) == HydJobResult::Succeeded, "first of two batched replies is dispatched");
    check(jobs.waitForJob(103, 10s) == HydJobResult::Failed, "second of two batched replies is dispatched");

    // ... and the stream is still in sync after all of the above.
    post(104);
    writeAll(client, hydrateResult(104, "\"status\":\"OK\""));
    check(jobs.waitForJob(104, 10s) == HydJobResult::Succeeded, "the stream stays in sync");

    // A silent client must time out, bounded by wall-clock time.
    post(105);
    const auto beforeTimeout = std::chrono::steady_clock::now();
    const auto timedOut = jobs.waitForJob(105, 500ms);
    const auto waited = std::chrono::steady_clock::now() - beforeTimeout;
    check(timedOut == HydJobResult::TimedOut, "a silent client is reported as a timeout");
    check(waited >= 450ms && waited < 30s, "the timeout is bounded by wall-clock time");

    // A reply arriving later must be observed without waiting out a long backoff.
    post(106);
    std::thread late([&] {
        std::this_thread::sleep_for(300ms);
        writeAll(client, hydrateResult(106, "\"status\":\"OK\""));
    });
    const auto beforeLate = std::chrono::steady_clock::now();
    const auto lateResult = jobs.waitForJob(106, 60s);
    const auto latency = std::chrono::steady_clock::now() - beforeLate;
    late.join();
    check(lateResult == HydJobResult::Succeeded, "a late reply is picked up");
    check(latency < 10s, "a late reply is not delayed by a growing backoff");

    // Concurrent openers of one file share a job.
    bool created = false;
    check(jobs.joinOrCreate("./a", 201, created) == 201 && created, "the first opener creates the job");
    check(jobs.joinOrCreate("./a", 202, created) == 201 && !created, "a second opener of the same file joins the job");

    // A rename moves the job with the file, and a directory rename moves the jobs below it.
    jobs.renamePath("./a", "./b");
    check(jobs.joinOrCreate("./b", 205, created) == 201 && !created, "a renamed file still joins its job");
    check(jobs.joinOrCreate("./a", 206, created) == 206 && created, "the old path no longer joins the job");
    jobs.renamePath("./b", "./dir/b");
    jobs.renamePath("./dir", "./moved");
    check(jobs.joinOrCreate("./moved/b", 207, created) == 201 && !created, "a job follows a renamed parent directory");

    // The job is kept until the last waiter has released it, and a settled job is not joined.
    HydJob job;
    jobs.setState(201, HydJobState::Success);
    check(jobs.joinOrCreate("./moved/b", 208, created) == 208 && created, "a settled job is not joined by new openers");
    for (int i = 0; i < 3; ++i) { // the creator and three joiners above hold four references
        jobs.release(201);
    }
    check(jobs.get(201, job), "the job survives while a waiter holds it");
    jobs.release(201);
    check(!jobs.get(201, job), "the job is erased after the last release");

    // The answer to a dehydration request tells a refusal from an error.
    const auto startJob = [&](int id) { jobs.insert(id, HydJob{._state = HydJobState::Running, ._refs = 1, ._path = {}}); };
    const auto dehydrationAnswer = [&](int id, const std::string &argumentsBody) {
        startJob(id);
        writeAll(client, dehydrateResult(id, argumentsBody));
        return jobs.waitForJob(id, 10s);
    };
    check(dehydrationAnswer(301, "\"status\":\"OK\"") == HydJobResult::Succeeded, "the client permits to dehydrate a file");
    check(dehydrationAnswer(302, "\"status\":\"REFUSED\"") == HydJobResult::Refused, "the client refuses to dehydrate a file");
    check(dehydrationAnswer(303, "\"error\":\"command not found\"") == HydJobResult::Failed, "the client does not support dehydration requests");

    // Nobody waits for the client any more once everything is cancelled.
    startJob(401);
    startJob(402);
    auto cancelled = std::async(std::launch::async, [&] { return jobs.waitForJob(401, 60s); });
    check(cancelled.wait_for(200ms) == std::future_status::timeout, "a job waits for the client");
    jobs.cancelAll();
    check(cancelled.wait_for(10s) == std::future_status::ready && cancelled.get() == HydJobResult::Failed, "cancelling ends a running wait");
    check(jobs.waitForJob(402, 60s) == HydJobResult::Failed, "a wait that starts after cancelling fails at once");

    // A caller must never be left waiting for a message that was never queued.
    socketThread.ExitThread();
    auto dropped = std::make_shared<MsgData>();
    dropped->msg = "V2/HYDRATE_FILE";
    dropped->id = 107;
    check(!socketThread.PostMsg(dropped), "PostMsg reports messages dropped during shutdown");

    close(client);
    close(server);
    std::error_code ec;
    std::filesystem::remove_all(std::filesystem::path(socketPath).parent_path(), ec);

    return testResult();
}
