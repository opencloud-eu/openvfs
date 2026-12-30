/*
 * openvfsfuse - a Fuse layer to handle virtual filesystem items of cloud storage
 * Copyright (C) 2025  Klaas Freitag <k.freitag@opencloud.eu>
 *
 * Original code of this file:
 * Copyright (c) 2022 David Lafreniere, licensed under MIT License
 * (See LICENSE file in 3rdparty dir)
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "socketthread.h"
#include "sharedmap.h"
#include "strtools.h"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <nlohmann/json.hpp>


using namespace std;

#define MSG_EXIT_THREAD 1
#define MSG_POST_USER_DATA 2
#define MSG_TIMER 3

namespace {
/// Upper bound for the receive buffer. A message from the socket API is a
/// single JSON line and stays far below this; anything larger means the peer
/// is not speaking the protocol.
constexpr size_t MaxRxBufferSize = 1024 * 100;
constexpr size_t SingleReadBufferSize = 1024 * 4;
}

using json = nlohmann::json;

struct ThreadMsg
{
    ThreadMsg(int i, std::shared_ptr<void> m)
    {
        id = i;
        msg = m;
    }
    int id;
    std::shared_ptr<void> msg;
};

//----------------------------------------------------------------------------
// SocketThread
//----------------------------------------------------------------------------
SocketThread::SocketThread(const std::string &threadName, SharedMap &map)
    : m_thread(nullptr)
    , m_exit(false)
    , m_timerExit(false)
    , THREAD_NAME(threadName)
    , _socket(-1)
    , _sharedMap(map)
{
}

//----------------------------------------------------------------------------
// ~SocketThread
//----------------------------------------------------------------------------
SocketThread::~SocketThread()
{
    ExitThread();
}

//----------------------------------------------------------------------------
// CreateThread
//----------------------------------------------------------------------------
bool SocketThread::CreateThread(const std::string& socketPath)
{
    bool re{true};

    if (!m_thread) {
        m_threadStartFuture = m_threadStartPromise.get_future();

        m_thread = std::unique_ptr<std::thread>(new thread(&SocketThread::Process, this));

        auto handle = m_thread->native_handle();
        SetThreadName(handle, THREAD_NAME);

        // Wait for the thread to enter the Process method
        m_threadStartFuture.get();
        _socketPath = socketPath;

        re = initSocket();
    }

    return re;
}

bool SocketThread::initSocket()
{
    assert(!_socketPath.empty());

    _socket = socket(AF_UNIX, SOCK_STREAM, 0);
    if (_socket < 0) {
        return false;
    }
    // Put the socket in non-blocking mode:
    if (fcntl(_socket, F_SETFL, fcntl(_socket, F_GETFL) | O_NONBLOCK) < 0) {
        // handle error
        perror("fcntl");
        close(_socket);
        _socket = -1;
        return false;
    }

    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;

    std::strncpy(addr.sun_path, _socketPath.c_str(), sizeof(addr.sun_path) - 1);

    if (connect(_socket, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("connect");
        close(_socket);
        _socket = -1;
        return false;
    }

    /* send  a welcome message to the SocketAPI */
    std::shared_ptr<MsgData> msgData(new MsgData());
    msgData->msg = "VERSION";
    PostMsg(msgData);

    return true;
}

bool SocketThread::socketSendMsg(std::shared_ptr<MsgData> msgData)
{
    std::string msg{msgData->msg};

    // prepare the OpenCloud message to be sent over the wire
    if (msg.empty() || _socket == -1) {
        return false;
    }

    const json j = {
        {"id", std::to_string(msgData->id)}, {"arguments", {{"file", msgData->file}, {"fileId", msgData->fileId}, {"requester", msgData->requester}}}};

    msg += ":";
    msg += j.dump();
    msg += '\n';

    cout << "Raw message: " << msg << endl;
    // send message
    ssize_t value;

    // the msg buffer is sent to the socket, and SIGPIPE is ignored. If SIGPIPE is not ignored,
    // it could bring down the entire fuse layer in case the peer closes the socket, which would
    // generate the signal
    value = send(_socket, msg.c_str(), msg.size(), MSG_NOSIGNAL);
    if (value < 0) {
        perror("send");
        close(_socket);
        // Mark the descriptor as gone so we do not keep reading from and
        // writing to a closed fd on every subsequent tick.
        _socket = -1;
        return false;
    }

    std::cout << "Sent message: " << msg << std::endl;
    return true;
    // openvfsfuse_log(socket_path.c_str(), "socket send", value, "Message: %s", msg.c_str());
}

void SocketThread::processSocketInput()
{
    if (_socket < 0) {
        // the socket can only be -1 if the connection was closed by the peer.
        // But this fuse layer is completely controlled by the client, which is
        // the peer, so every reconnect attempt will fail.
        // Also, if the client goes down and closes the socket, this fuse is also
        // closed down.
        return;
    }

    // The socket is a SOCK_STREAM and carries no message boundaries: a single
    // read may return a fragment of a message, several messages at once, or
    // both. Accumulate into _rxBuffer and only dispatch complete lines.
    char buf[SingleReadBufferSize];

    bool contRead{true};
    ssize_t n;
    while (contRead) {
        n = read(_socket, buf, sizeof(buf));

        if (n > 0) {
            // all good, we read something and continue to do so
            _rxBuffer.append(buf, n);
        } else if (n == 0) {
            // Peer closed the connection. Whatever is left in the buffer will
            // be interpreted - and remaining incompleted reads will be erased.
            std::cerr << "Socket closed by peer" << std::endl;
            contRead = false;
        } else if (n < 0) {
            // error condition
            if (errno == EINTR) {
                // continue reading
            } else {
                // stop reading in all other error conditions
                contRead = false;

                // EAGAIN means that no data is available at the moment, which is
                // not an issue for non blocking sockets. All other errnos are.
                if (errno != EAGAIN
#if EAGAIN != EWOULDBLOCK
                    && errno != EWOULDBLOCK
#endif
                ) {
                    // a serious errno was set
                    perror("socket read");
                }
            }
        }
    }

    // handle the contents of _rxBuffer here
    size_t newpos, pos{0};
    while ((newpos = _rxBuffer.find('\n', pos)) != std::string::npos) {
        handleReceivedMsg(_rxBuffer.substr(pos, newpos - pos));
        pos = newpos + 1;
    }
    _rxBuffer.erase(0, pos); // clear everything that was processed

    // A peer that never sends a newline must not be able to grow our buffer
    // without bound.
    // Also, if n == 0 because that are useless fragments after connection closed
    if (n == 0 || _rxBuffer.size() > MaxRxBufferSize) {
        std::cerr << "Discarding " << _rxBuffer.size() << " bytes from the socket API" << std::endl;
        _rxBuffer.clear();
    }
}

void SocketThread::handleReceivedMsg(const std::string &msg)
{
    string msgType, msgAttr;
    if (msg.empty()) {
        return;
    }

    cout << "Handle single message " << msg << endl;

    size_t found = msg.find(':');
    if (found != string::npos) {
        msgType = msg.substr(0, found);
        msgAttr = msg.substr(found + 1, string::npos);
    } else {
        std::cerr << "Invalid message format: " << msg << std::endl;
        return;
    }

    const bool isDehydration = msgType == "V2/DEHYDRATE_FILE_RESULT";
    if (msgType == "V2/HYDRATE_FILE_RESULT" || isDehydration) {
        int id = -1;
        std::string status;

        try {
            const auto j = json::parse(msgAttr);
            id = std::stoi(j["id"].get<string>());
            const auto arguments = j["arguments"].get<json>();
            if (arguments.contains("error")) {
                std::cerr << "Error from socket API for Id " << id << ": " << arguments["error"].get<string>() << std::endl;
            } else {
                status = arguments["status"].get<string>();
            }
        } catch (json::exception &e) {
            std::cerr << "Invalid JSON message: " << msgAttr << e.what() << std::endl;
            return;
        }

        if (id > 0) {
            auto res{HydJobState::Failed}; // Default set to fail
            if (status == "OK") {
                res = HydJobState::Success; // good!
            } else if (isDehydration && !status.empty()) {
                res = HydJobState::Refused;
            } else {
                cout << "ERROR from socket API for Id" << id << endl;
            }

            bool ok = _sharedMap.setState(id, res);
            if (!ok) {
                // the id could not be set. That means, the job was not inserted.
                std::cerr << "Job not found:" << id << endl;
            } else {
                cout << "Setting Job ID " << id << " to result " << (status.empty() ? "error" : status) << endl;
            }
        }
    } else if (msgType == "VERSION") {
        vector<string> attribs = StrTools::split(msgAttr, ':');
        if (attribs.size() == 3) {
            cout << "Got PID of the Desktop Client: " << attribs.at(2) << endl;
            _sharedMap.setDesktopClientPid(std::stol(attribs.at(2)));
        }
    }
}


//----------------------------------------------------------------------------
// GetThreadId
//----------------------------------------------------------------------------
std::thread::id SocketThread::GetThreadId()
{
    assert(m_thread);
    return m_thread->get_id();
}

//----------------------------------------------------------------------------
// GetCurrentThreadId
//----------------------------------------------------------------------------
std::thread::id SocketThread::GetCurrentThreadId()
{
    return this_thread::get_id();
}

//----------------------------------------------------------------------------
// GetQueueSize
//----------------------------------------------------------------------------
size_t SocketThread::GetQueueSize()
{
    lock_guard<mutex> lock(m_mutex);
    return m_queue.size();
}

//----------------------------------------------------------------------------
// SetThreadName
//----------------------------------------------------------------------------
void SocketThread::SetThreadName([[maybe_unused]] std::thread::native_handle_type handle, [[maybe_unused]] const std::string &name)
{
#ifdef WIN32
    // Set the thread name so it shows in the Visual Studio Debug Location toolbar
    std::wstring wstr(name.begin(), name.end());
    HRESULT hr = SetThreadDescription(handle, wstr.c_str());
    if (FAILED(hr)) {
        // Handle error if needed
    }
#endif
}

//----------------------------------------------------------------------------
// ExitThread
//----------------------------------------------------------------------------
void SocketThread::ExitThread()
{
    if (!m_thread) {
        return;
    }

    // Create a new ThreadMsg
    std::shared_ptr<ThreadMsg> threadMsg(new ThreadMsg(MSG_EXIT_THREAD, nullptr));

    // Put exit thread message into the queue
    {
        // Set under the queue mutex so PostMsg() can't enqueue behind the exit message
        lock_guard<mutex> lock(m_mutex);
        m_exit.store(true);
        m_queue.push(threadMsg);
        m_cv.notify_one();
    }

    m_thread->join();

    // Clear the queue if anything added while waiting for join
    {
        lock_guard<mutex> lock(m_mutex);
        m_thread = nullptr;
        while (!m_queue.empty())
            m_queue.pop();
    }
}

//----------------------------------------------------------------------------
// PostMsg
//----------------------------------------------------------------------------
bool SocketThread::PostMsg(std::shared_ptr<MsgData> data)
{
    lock_guard<mutex> lock(m_mutex);
    if (m_exit.load()) {
        return false;
    }
    assert(m_thread);

    // Create a new ThreadMsg
    std::shared_ptr<ThreadMsg> threadMsg(new ThreadMsg(MSG_POST_USER_DATA, data));

    // Add user data msg to queue and notify worker thread

    m_queue.push(threadMsg);
    m_cv.notify_one();

    return true;
}

//----------------------------------------------------------------------------
// TimerThread
//----------------------------------------------------------------------------
void SocketThread::TimerThread()
{
    while (!m_timerExit) {
        // Sleep for 250mS then put a MSG_TIMER into the message queue
        std::this_thread::sleep_for(std::chrono::milliseconds(250));

        std::shared_ptr<ThreadMsg> threadMsg(new ThreadMsg(MSG_TIMER, nullptr));

        // Add timer msg to queue and notify worker thread
        lock_guard<mutex> lock(m_mutex);
        m_queue.push(threadMsg);
        m_cv.notify_one();
    }
}

//----------------------------------------------------------------------------
// Process
//----------------------------------------------------------------------------
void SocketThread::Process()
{
    // Signal that the thread has started processing to notify CreateThread
    m_threadStartPromise.set_value();

    m_timerExit = false;
    std::thread timerThread(&SocketThread::TimerThread, this);

    while (1) {
        std::shared_ptr<ThreadMsg> msg;
        {
            // Wait for a message to be added to the queue
            std::unique_lock<std::mutex> lk(m_mutex);
            while (m_queue.empty())
                m_cv.wait(lk);

            if (m_queue.empty())
                continue;

            msg = m_queue.front();
            m_queue.pop();
        }

        // The msg->id is an Id to identify the kind of thread msg. It is
        // not the transfer id of the client job
        switch (msg->id) {
        case MSG_POST_USER_DATA: {
            if (msg->msg) {
                std::cout << "Received user data message" << std::endl;
            }
            assert(msg->msg);

            auto msgData = std::static_pointer_cast<MsgData>(msg->msg);
            cout << "Sending " << msgData->id << ": " << msgData->msg << " " << msgData->file << " on " << THREAD_NAME << endl;

            if (!socketSendMsg(msgData)) {
                cout << "Failed to send msg " << msgData->id << ": " << msgData->msg.c_str() << endl;
                // The job was registered by the caller before it posted the
                // message, so a failure to send has to be published as such.
                // Otherwise the caller waits out its full timeout for a
                // request that never left the machine.
                if (msgData->id > 0) {
                    _sharedMap.setState(msgData->id, HydJobState::Failed);
                }
            }
            break;
        }

        case MSG_TIMER: {
            // cout << "Timer expired on " << THREAD_NAME << endl;
            processSocketInput();
            break;
        }

        case MSG_EXIT_THREAD: {
            m_timerExit = true;
            // if (msgData->id > 0) {
            //     _sharedMap.insert(msgData->id, 2);
            // }
            timerThread.join();
            return;
        }

        default:
            assert(false);
        }
    }
    std::cout << "SocketThread exiting" << std::endl;
}
